// SPDX-License-Identifier: GPL-2.0-only
#include "ub-app.h"
#include <cstdlib>

#include "ub-traffic-gen.h"

#include "ns3/callback.h"
#include "ns3/enum.h"
#include "ns3/log.h"
#include "ns3/simulator.h"
#include "ns3/ub-ctp.h"
#include "ns3/ub-controller.h"
#include "ns3/ub-datalink.h"
#include "ns3/ub-network-address.h"
#include "ns3/ub-header.h"
#include "ns3/ub-datatype.h"
#include "ns3/ub-function.h"
#include "ns3/ub-port.h"
#include "ns3/ub-routing-process.h"
#include "ns3/ub-transaction.h"
#include "ns3/ub-utils.h"
#include "ns3/uinteger.h"

namespace ns3
{

namespace
{
// Per requester: every timed-out WQE is counted, only this many are printed.
constexpr uint32_t KvTimeoutErrorPrintLimit = 10;
} // namespace

NS_LOG_COMPONENT_DEFINE("UbApp");

NS_OBJECT_ENSURE_REGISTERED(UbApp);

TypeId
UbApp::GetTypeId(void)
{
    static TypeId tid =
        TypeId("ns3::UbApp")
            .SetParent<Application>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbApp>()
            .AddAttribute("EnableMultiPath",
                          "Enable multi-path transport: create TPs on multiple source ports toward "
                          "the same destination.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbApp::m_multiPathEnable),
                          MakeBooleanChecker())
            .AddAttribute("EnableTaskScopedJettyDestroy",
                          "Destroy standard-driver task-scoped Jetties after task completion.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbApp::m_enableTaskScopedJettyDestroy),
                          MakeBooleanChecker())
            .AddAttribute(
                "EnablePlannedTpConnectionDestroy",
                "Destroy exact standard-driver-owned TP connections after their last planned use.",
                BooleanValue(true),
                MakeBooleanAccessor(&UbApp::m_enablePlannedTpConnectionDestroy),
                MakeBooleanChecker())
            .AddAttribute("RoutingType",
                          "UB routing type used by application-created transport channels.",
                          EnumValue(RoutingType::PER_FLOW_SHORTEST_PATHS),
                          MakeEnumAccessor<RoutingType>(&UbApp::m_routingType),
                          MakeEnumChecker(RoutingType::PER_FLOW_ALL_PATHS,
                                          "PER_FLOW_ALL_PATHS",
                                          RoutingType::PER_PACKET_ALL_PATHS,
                                          "PER_PACKET_ALL_PATHS",
                                          RoutingType::PER_FLOW_SHORTEST_PATHS,
                                          "PER_FLOW_SHORTEST_PATHS",
                                          RoutingType::PER_PACKET_SHORTEST_PATHS,
                                          "PER_PACKET_SHORTEST_PATHS"))
            .AddAttribute("TransportMode",
                          "Transport mode used for URMA traffic.",
                          EnumValue(TransportMode::RTP),
                          MakeEnumAccessor<TransportMode>(&UbApp::m_transportMode),
                          MakeEnumChecker(TransportMode::RTP, "RTP", TransportMode::CTP, "CTP"))
            .AddAttribute("LocalEntityId",
                          "Default local entity id used for CTP URMA traffic.",
                          UintegerValue(1),
                          MakeUintegerAccessor(&UbApp::m_localEntityId),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("PeerEntityId",
                          "Default peer entity id used for CTP URMA traffic.",
                          UintegerValue(1),
                          MakeUintegerAccessor(&UbApp::m_peerEntityId),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute(
                "CtpUseUnboundSourceJetty",
                "When true, CTP reuses one unbound source Jetty per source entity and VL.",
                BooleanValue(false),
                MakeBooleanAccessor(&UbApp::m_ctpUseUnboundSourceJetty),
                MakeBooleanChecker())
            .AddAttribute("CqeEnabled",
                          "When true, the CTP requester sends a completion notification (CQE) "
                          "back to the responder on each URMA READ completion, so the in-network "
                          "RP can piggyback a rate onto it.",
                           BooleanValue(false),
                           MakeBooleanAccessor(&UbApp::m_cqeEnabled),
                           MakeBooleanChecker())
            .AddAttribute("KvRetransmitTimeout",
                           "KV-push: fallback loss detection. When no data of a task arrives "
                           "for this long and the task is incomplete, the requester re-reads "
                           "the rest of it (doubled per consecutive failure, up to 8x). Holes "
                           "seen earlier are re-read after KvHoleTimeout instead.",
                           TimeValue(MilliSeconds(1)),
                           MakeTimeAccessor(&UbApp::m_kvRetransmitTimeout),
                           MakeTimeChecker())
            .AddAttribute("KvRequestTimeout",
                           "KV-push: fallback for a task of which nothing has been received "
                           "yet. Longer than KvRetransmitTimeout because the first bytes only "
                           "wait in the 1825 request queue, the SSD and the fabric queues. With "
                           "KvReReadEnabled false nothing is re-sent: a WQE that got no data "
                           "within this time is reported as an error.",
                           TimeValue(MilliSeconds(5)),
                           MakeTimeAccessor(&UbApp::m_kvRequestTimeout),
                           MakeTimeChecker())
            .AddAttribute("KvHoleTimeout",
                           "KV-push: grace period before the requester re-reads a hole. A "
                           "frame received beyond the contiguous prefix (or the WQE-done "
                           "marker) starts it; the hole is re-read only if the prefix has not "
                           "advanced when it expires.",
                           TimeValue(MicroSeconds(100)),
                           MakeTimeAccessor(&UbApp::m_kvHoleTimeout),
                           MakeTimeChecker())
            .AddAttribute("KvRereadWholeTail",
                           "KV-push re-read scope. True: re-read everything from the contiguous "
                           "prefix to the end of the task (go-back-N: few large re-reads, more "
                           "duplicate data). False: re-read only up to the first frame already "
                           "received beyond the prefix (one small hole at a time, sequential).",
                           BooleanValue(true),
                           MakeBooleanAccessor(&UbApp::m_kvRereadWholeTail),
                           MakeBooleanChecker())
            .AddAttribute("KvQpsPerPort",
                          "KV-push: QPs a requester spreads its reads to one (destination ASU port, "
                          "priority) over; each request goes to the QP with the fewest bytes in flight.",
                          UintegerValue(1),
                          MakeUintegerAccessor(&UbApp::m_kvQpsPerPort),
                          MakeUintegerChecker<uint32_t>(1, 256))
            .AddAttribute("KvBatchCount",
                          "KV-push: IOs named by one READ request header (a batch); the 1815e "
                          "chains and credits each IO of the batch on its own.",
                          UintegerValue(1),
                          MakeUintegerAccessor(&UbApp::m_kvBatchCount),
                          MakeUintegerChecker<uint32_t>(1, 0xFFFF))
            .AddAttribute("KvCnpInterval",
                           "KV-push scheme 1: minimum interval between the CNPs the requester "
                           "sends for one QP while it keeps receiving FECN-marked data.",
                           TimeValue(MicroSeconds(50)),
                           MakeTimeAccessor(&UbApp::m_kvCnpInterval),
                           MakeTimeChecker())
            .AddAttribute("KvReReadEnabled",
                           "KV-push: whether the requester re-reads a WQE whose data stops "
                           "arriving. Off by default: on a lossless fabric (PFC plus credit "
                           "backpressure) a stalled WQE is held rather than lost and a "
                           "timer-driven re-read would only duplicate it, so a WQE without any "
                           "data within KvRequestTimeout is reported as an error instead.",
                           BooleanValue(false),
                           MakeBooleanAccessor(&UbApp::m_kvReReadEnabled),
                           MakeBooleanChecker())
            .AddAttribute("KvMaxRetransmits",
                           "KV-push: consecutive re-reads of one task without any progress "
                           "before the requester stops retrying.",
                           UintegerValue(100),
                           MakeUintegerAccessor(&UbApp::m_kvMaxRetransmits),
                           MakeUintegerChecker<uint32_t>())
            .AddTraceSource("MemTaskStartsNotify",
                            "MEM Task Starts, taskId",
                            MakeTraceSourceAccessor(&UbApp::m_traceMemTaskStartsNotify),
                            "ns3::UbApp::MemTaskStartsNotify")
            .AddTraceSource("MemTaskCompletesNotify",
                            "MEM Task Completes, taskId",
                            MakeTraceSourceAccessor(&UbApp::m_traceMemTaskCompletesNotify),
                            "ns3::UbApp::MemTaskCompletesNotify")
            .AddTraceSource("ComputeTaskQueuedNotify",
                            "COMPUTE Task Queued, taskId",
                            MakeTraceSourceAccessor(&UbApp::m_traceComputeTaskQueuedNotify),
                            "ns3::UbApp::ComputeTaskQueuedNotify")
            .AddTraceSource("ComputeTaskStartsNotify",
                            "COMPUTE Task Starts, taskId",
                            MakeTraceSourceAccessor(&UbApp::m_traceComputeTaskStartsNotify),
                            "ns3::UbApp::ComputeTaskStartsNotify")
            .AddTraceSource("ComputeTaskCompletesNotify",
                            "COMPUTE Task Completes, taskId",
                            MakeTraceSourceAccessor(&UbApp::m_traceComputeTaskCompletesNotify),
                            "ns3::UbApp::ComputeTaskCompletesNotify")
            .AddTraceSource("WqeTaskStartsNotify",
                            "WQE Task Starts, taskId",
                            MakeTraceSourceAccessor(&UbApp::m_traceWqeTaskStartsNotify),
                            "ns3::UbApp::WqeTaskStartsNotify")
            .AddTraceSource("WqeTaskCompletesNotify",
                            "WQE Task Completes, taskId",
                            MakeTraceSourceAccessor(&UbApp::m_traceWqeTaskCompletesNotify),
                            "ns3::UbApp::WqeTaskCompletesNotify")
            .AddTraceSource("KvTaskCompletesNotify",
                            "KV-push IO completes: node, task, QPN, bytes, request time, re-reads",
                            MakeTraceSourceAccessor(&UbApp::m_traceKvTaskCompletesNotify),
                            "ns3::UbApp::KvTaskCompletesNotify")
            .AddTraceSource("KvTaskRereadNotify",
                            "KV-push IO re-read: node, task, QPN, from seq, end seq",
                            MakeTraceSourceAccessor(&UbApp::m_traceKvTaskRereadNotify),
                            "ns3::UbApp::KvTaskRereadNotify");
    return tid;
}

UbApp::UbApp()
{
}

UbApp::~UbApp()
{
}

void
UbApp::SetFinishCallback(Callback<void, uint32_t, uint32_t> cb, Ptr<UbJetty> jetty)
{
    jetty->SetClientCallback(cb);
}

void
UbApp::SetFinishCallback(Callback<void, uint32_t> cb, Ptr<UbLdstInstance> ubLdstInstance)
{
    ubLdstInstance->SetClientCallback(cb);
}

void
UbApp::DoDispose(void)
{
    for (auto& entry : m_completionVisibilityEvents)
    {
        Simulator::Cancel(entry.second);
    }
    m_completionVisibilityEvents.clear();
    for (auto& entry : m_kvRxTasks)
    {
        entry.second.idleTimer.Cancel();
        entry.second.holeTimer.Cancel();
    }
    m_kvRxTasks.clear();
    m_kvSendEvent.Cancel();
    if (m_kvRequestTimeouts > 0)
    {
        utils::UbUtils::Get()->PrintTimestamp("[kv] node " + std::to_string(GetNode()->GetId()) +
                                             ": " + std::to_string(m_kvRequestTimeouts) +
                                             " WQEs got no data within " +
                                             std::to_string(m_kvRequestTimeout.GetMicroSeconds()) +
                                             "us of their request; not re-read");
    }
    Application::DoDispose();
}

void
UbApp::SetTransportMode(TransportMode mode)
{
    m_transportMode = mode;
}

void
UbApp::SetLocalEntityId(uint32_t localEntityId)
{
    m_localEntityId = localEntityId;
}

void
UbApp::SetPeerEntityId(uint32_t peerEntityId)
{
    m_peerEntityId = peerEntityId;
}

void
UbApp::SendTraffic(TrafficRecord record)
{
    NS_ABORT_MSG_IF(record.priority < 0 || static_cast<uint32_t>(record.priority) > UB_PRIORITY_MAX,
                    "Invalid priority field in traffic.csv; valid range is 0.."
                        << static_cast<uint32_t>(UB_PRIORITY_MAX));

    UbTrafficGen::RuntimeTask task;
    task.taskId = static_cast<uint32_t>(record.taskId);
    task.sourceNode = static_cast<uint32_t>(record.sourceNode);
    task.destNode = static_cast<uint32_t>(record.destNode);
    task.dataSize = static_cast<uint32_t>(record.dataSize);
    task.priority = static_cast<uint8_t>(record.priority);
    task.delay = record.delay.empty() ? Time(0) : Time(record.delay);
    task.srcPortId = record.srcPortId;
    task.dstPortId = record.dstPortId;
    task.hasSrcPortId = record.hasSrcPortId;
    task.hasDstPortId = record.hasDstPortId;
    UbTrafficGen::ParseTaskOperation(task,
                                     record.opType,
                                     record.atomicSubOperation,
                                     record.requestPayloadBytes);
    SendTraffic(task);
}

void
UbApp::SendCtpUrmaTraffic(TrafficRecord record)
{
    NS_ABORT_MSG_IF(record.priority < 0 || static_cast<uint32_t>(record.priority) > UB_PRIORITY_MAX,
                    "Invalid priority field in traffic.csv; valid range is 0.."
                        << static_cast<uint32_t>(UB_PRIORITY_MAX));

    UbTrafficGen::RuntimeTask task;
    task.taskId = static_cast<uint32_t>(record.taskId);
    task.sourceNode = static_cast<uint32_t>(record.sourceNode);
    task.destNode = static_cast<uint32_t>(record.destNode);
    task.dataSize = static_cast<uint32_t>(record.dataSize);
    task.priority = static_cast<uint8_t>(record.priority);
    task.srcPortId = record.srcPortId;
    task.dstPortId = record.dstPortId;
    task.hasSrcPortId = record.hasSrcPortId;
    task.hasDstPortId = record.hasDstPortId;
    UbTrafficGen::ParseTaskOperation(task,
                                     record.opType,
                                     record.atomicSubOperation,
                                     record.requestPayloadBytes);
    SendCtpUrmaTraffic(task);
}

void
UbApp::SendCtpUrmaTraffic(UbTrafficGen::RuntimeTask task)
{
    NS_ABORT_MSG_IF(!UbTrafficGen::IsUrmaTask(task.op),
                    "CTP traffic requires an URMA Read/Write/atomic operation");

    Ptr<UbController> controller = GetNode()->GetObject<UbController>();
    NS_ABORT_MSG_IF(controller == nullptr, "CTP transport mode requires UbController");
    Ptr<UbFunction> ubFunc = controller->GetUbFunction();
    NS_ABORT_MSG_IF(ubFunc == nullptr, "CTP transport mode requires UbFunction");
    NS_ABORT_MSG_IF(controller->GetUbTransaction() == nullptr,
                    "CTP transport mode requires UbTransaction");

    Ptr<UbCtpTransportService> service = controller->GetCtpTransportService();
    service->SetRoutingType(m_routingType);

    const uint32_t srcEntityId = m_localEntityId;
    const uint32_t dstEntityId = m_peerEntityId;
    NS_ABORT_MSG_IF(task.hasSrcPortId && task.srcPortId > CTP_MAX_CNA16_PORT_ID,
                    "CTP source port " << task.srcPortId << " cannot be encoded as CNA16");
    NS_ABORT_MSG_IF(task.hasDstPortId && task.dstPortId > CTP_MAX_CNA16_PORT_ID,
                    "CTP destination port " << task.dstPortId << " cannot be encoded as CNA16");
    NS_ABORT_MSG_IF(!controller->AreCtpEntitiesFrozen(),
                    "CTP source Entity registry must be frozen before traffic activation");
    NS_ABORT_MSG_IF(!controller->HasCtpEntity(srcEntityId),
                    "CTP source Entity " << srcEntityId << " is not configured on node "
                                          << GetNode()->GetId());
    NS_ABORT_MSG_IF(task.hasSrcPortId &&
                        !controller->IsCtpEntityPortMember(srcEntityId, task.srcPortId),
                    "CTP source port " << task.srcPortId << " is not a member of Entity "
                                       << srcEntityId);

    Ptr<Node> peerNode = NodeList::GetNode(task.destNode);
    Ptr<UbController> peerController =
        peerNode == nullptr ? nullptr : peerNode->GetObject<UbController>();
    NS_ABORT_MSG_IF(peerController == nullptr, "CTP destination requires a peer UbController");
    NS_ABORT_MSG_IF(!peerController->AreCtpEntitiesFrozen(),
                    "CTP destination Entity registry must be frozen before traffic activation");
    NS_ABORT_MSG_IF(!peerController->HasCtpEntity(dstEntityId),
                    "CTP destination Entity " << dstEntityId << " is not configured on node "
                                               << task.destNode);
    NS_ABORT_MSG_IF(task.hasDstPortId &&
                        !peerController->IsCtpEntityPortMember(dstEntityId, task.dstPortId),
                    "CTP destination port " << task.dstPortId << " is not a member of Entity "
                                            << dstEntityId);
    const uint8_t vl = task.priority;
    uint32_t jettyNum = m_jettyNum;
    Ptr<UbJetty> jetty;
    if (m_ctpUseUnboundSourceJetty)
    {
        jetty = GetOrCreateCtpUnboundJetty(task.sourceNode, srcEntityId, vl, &jettyNum);
    }
    else
    {
        jetty = GetOrCreateCtpBoundJetty(task.sourceNode,
                                         task.destNode,
                                         srcEntityId,
                                         dstEntityId,
                                         vl,
                                         &jettyNum);
    }
    if (!ubFunc->IsJettyAcceptingWqes(jettyNum))
    {
        NS_LOG_WARN("CTP WQE submission rejected because Jetty " << jettyNum << " is draining");
        return;
    }
    service->SetRoutingType(m_routingType);
    UbCtpEntityKey key{.srcEntityId = srcEntityId,
                       .dstNodeId = task.destNode,
                       .dstEntityId = dstEntityId,
                       .vl = vl};
    const UbCtpEntityKey jettyKey =
        m_ctpUseUnboundSourceJetty ? service->MakeSourceGroupKeyForRequest(key) : key;
    const auto preparation = service->PrepareJettyWithResult(jetty, jettyKey);
    NS_ABORT_MSG_IF(!preparation.IsSuccess(), preparation.message);

    NS_LOG_INFO("CTP WQE Starts, jettyNum: " << jettyNum << " taskId: " << task.taskId);
    WqeTaskStartsNotify(GetNode()->GetId(), jettyNum, task.taskId);

    UbTransactionOpcode type = UbTrafficGen::GetUrmaTaskOpcode(task.op);
    Ptr<UbWqe> wqe =
        ubFunc->CreateWqe(task.sourceNode, task.destNode, task.dataSize, task.taskId, type);
    if (task.atomicOptions)
    {
        wqe->SetAtomicOptions(*task.atomicOptions);
    }
    wqe->SetSrcEntityId(srcEntityId);
    wqe->SetDstEntityId(dstEntityId);
    wqe->SetSport(task.hasSrcPortId ? static_cast<uint8_t>(task.srcPortId)
                                    : CTP_WILDCARD_PORT);
    wqe->SetDport(task.hasDstPortId ? static_cast<uint8_t>(task.dstPortId)
                                    : CTP_WILDCARD_PORT);
    wqe->SetPriority(task.priority);
    controller->GetUbTransaction()->SetTransactionServiceMode(jettyNum,
                                                              TransactionServiceMode::ROI);
    jetty->SetNodeId(GetNode()->GetId());

    const UbWqeSubmissionResult submission = ubFunc->SubmitCtpWqe(wqe, jettyNum, jettyKey);
    NS_ABORT_MSG_IF(submission.status != UbWqeSubmissionStatus::ACCEPTED,
                    "Validated CTP WQE submission failed before transport start");
    service->StartJetty(jetty, jettyKey);

    if (m_cqeEnabled && task.op == UbTrafficGen::RuntimeTaskOp::URMA_READ)
    {
        m_readCompletionMeta[task.taskId] = ReadCompletionMeta{task.destNode, task.priority};
    }
}

Ptr<UbJetty>
UbApp::GetOrCreateCtpBoundJetty(uint32_t sourceNode,
                                uint32_t destNode,
                                uint32_t srcEntityId,
                                uint32_t dstEntityId,
                                uint8_t vl,
                                uint32_t* jettyNum)
{
    NS_ABORT_MSG_IF(jettyNum == nullptr, "CTP bound Jetty output number is required");
    Ptr<UbFunction> ubFunc = GetNode()->GetObject<UbController>()->GetUbFunction();
    const auto key = std::make_tuple(sourceNode, destNode, srcEntityId, dstEntityId, vl);
    auto it = m_ctpBoundJettyByFullKey.find(key);
    if (it != m_ctpBoundJettyByFullKey.end())
    {
        *jettyNum = it->second;
        Ptr<UbJetty> jetty = ubFunc->GetJetty(*jettyNum);
        NS_ABORT_MSG_IF(jetty == nullptr, "CTP bound Jetty table points to missing Jetty");
        return jetty;
    }

    while (ubFunc->IsJettyExists(m_jettyNum))
    {
        ++m_jettyNum;
    }
    ubFunc->CreateJetty(sourceNode, destNode, m_jettyNum);
    Ptr<UbJetty> jetty = ubFunc->GetJetty(m_jettyNum);
    NS_ABORT_MSG_IF(jetty == nullptr, "CTP URMA failed to create bound Jetty");
    SetFinishCallback(MakeCallback(&UbApp::OnTaskCompleted, this), jetty);
    *jettyNum = m_jettyNum;
    m_ctpBoundJettyByFullKey[key] = m_jettyNum;
    ++m_jettyNum;
    return jetty;
}

Ptr<UbJetty>
UbApp::GetOrCreateCtpUnboundJetty(uint32_t sourceNode,
                                  uint32_t srcEntityId,
                                  uint8_t vl,
                                  uint32_t* jettyNum)
{
    NS_ABORT_MSG_IF(jettyNum == nullptr, "CTP unbound Jetty output number is required");
    Ptr<UbFunction> ubFunc = GetNode()->GetObject<UbController>()->GetUbFunction();
    const auto key = std::make_tuple(sourceNode, srcEntityId, vl);
    auto it = m_ctpUnboundJettyBySourceEntityVl.find(key);
    if (it != m_ctpUnboundJettyBySourceEntityVl.end())
    {
        *jettyNum = it->second;
        Ptr<UbJetty> jetty = ubFunc->GetJetty(*jettyNum);
        NS_ABORT_MSG_IF(jetty == nullptr, "CTP unbound Jetty table points to missing Jetty");
        return jetty;
    }

    while (ubFunc->IsJettyExists(m_jettyNum))
    {
        ++m_jettyNum;
    }
    ubFunc->CreateJetty(sourceNode, m_jettyNum);
    Ptr<UbJetty> jetty = ubFunc->GetJetty(m_jettyNum);
    NS_ABORT_MSG_IF(jetty == nullptr, "CTP URMA failed to create unbound Jetty");
    SetFinishCallback(MakeCallback(&UbApp::OnTaskCompleted, this), jetty);
    *jettyNum = m_jettyNum;
    m_ctpUnboundJettyBySourceEntityVl[key] = m_jettyNum;
    ++m_jettyNum;
    return jetty;
}

void
UbApp::SendTraffic(UbTrafficGen::RuntimeTask task)
{
    if (task.op == UbTrafficGen::RuntimeTaskOp::LOCAL_READY)
    {
        UbTrafficGen::Get()->MarkTaskCompleted(task.taskId);
        return;
    }
    if (task.op == UbTrafficGen::RuntimeTaskOp::COMPUTE)
    {
        NS_LOG_INFO("COMPUTE task starts, taskId: " << task.taskId
                                                    << ", duration(ns): " << task.dataSize);
        Simulator::Schedule(NanoSeconds(task.dataSize),
                            &UbApp::CompleteComputeTask,
                            this,
                            task.taskId);
        return;
    }
    {
        static const bool kvPush = []() {
            BooleanValue enabled;
            return GlobalValue::GetValueByNameFailSafe("UB_KV_PUSH_MODE", enabled) && enabled.Get();
        }();
        if (kvPush && task.op == UbTrafficGen::RuntimeTaskOp::URMA_READ)
        {
            // KV-push protocol: one READ request per WQE; the ASU then actively pushes.
            QueueKvReadRequest(task);
            return;
        }
    }
    if (task.priority == 0)
    {
        NS_LOG_DEBUG("Task uses the highest priority, not recommended.");
    }

    if (task.op == UbTrafficGen::RuntimeTaskOp::MEM_STORE ||
        task.op == UbTrafficGen::RuntimeTaskOp::MEM_LOAD)
    {
        // 内存语义发送
        UbMemOperationType type = UbMemOperationType::STORE;
        if (task.op == UbTrafficGen::RuntimeTaskOp::MEM_LOAD)
        {
            type = UbMemOperationType::LOAD;
        }
        auto ldstInstance = GetNode()->GetObject<UbLdstInstance>();
        SetFinishCallback(MakeCallback(&UbApp::OnMemTaskCompleted, this), ldstInstance);
        NS_LOG_INFO("MEM Task Starts, taskId: " << task.taskId);
        MemTaskStartsNotify(GetNode()->GetId(), task.taskId);
        std::vector<uint32_t> threadIds = {0, 1};
        UintegerValue threadNum;
        ldstInstance->GetAttribute("ThreadNum", threadNum);
        if (threadNum.Get() == 1)
        {
            threadIds.resize(1);
        }
        ldstInstance->HandleLdstTask(task.sourceNode,
                                     task.destNode,
                                     task.dataSize,
                                     task.taskId,
                                     task.priority,
                                     type,
                                     threadIds,
                                     0,
                                     task.srcPortId,
                                     task.hasSrcPortId,
                                     task.dstPortId,
                                     task.hasDstPortId);
    }
    else if (UbTrafficGen::IsUrmaTask(task.op))
    {
        if (m_transportMode == TransportMode::CTP)
        {
            SendCtpUrmaTraffic(task);
            return;
        }

        // URMA发送
        Ptr<UbFunction> ubFunc = GetNode()->GetObject<UbController>()->GetUbFunction();
        Ptr<UbTransaction> ubTa = GetNode()->GetObject<UbController>()->GetUbTransaction();
        bool jettyExist = ubFunc->IsJettyExists(m_jettyNum);
        if (jettyExist)
        {
            NS_LOG_ERROR("Jetty already exists");
            return;
        }
        ubFunc->CreateJetty(task.sourceNode,
                            task.destNode,
                            m_jettyNum,
                            UbJettyLifetime::TASK_SCOPED);
        vector<uint32_t> tpns = GetNode()->GetObject<UbController>()->GetTpConnManager()->GetTpns(
            m_getTpnRule,
            RoutingTypeUsesShortestPaths(m_routingType),
            m_multiPathEnable,
            task.sourceNode,
            task.destNode,
            task.hasSrcPortId ? task.srcPortId : UINT32_MAX,
            task.hasDstPortId ? task.dstPortId : UINT32_MAX,
            task.priority);
        bool bindRst = ubTa->JettyBindTp(task.sourceNode,
                                         task.destNode,
                                         m_jettyNum,
                                         m_multiPathEnable,
                                         tpns,
                                         task.taskId);
        if (bindRst)
        {
            Ptr<UbJetty> curr_jetty = ubFunc->GetJetty(m_jettyNum);
            SetFinishCallback(MakeCallback(&UbApp::OnTaskCompleted, this), curr_jetty);
            NS_LOG_INFO("WQE Starts, jettyNum: " << m_jettyNum << " taskId: " << task.taskId);
            NS_LOG_INFO("Src: " << task.sourceNode << " Dst: " << task.destNode);
            WqeTaskStartsNotify(GetNode()->GetId(), m_jettyNum, task.taskId);
            NS_LOG_INFO("[APPLICATION INFO] taskId: " << task.taskId << ",start time:"
                                                      << Simulator::Now().GetNanoSeconds() << "ns");
            UbTransactionOpcode type = UbTrafficGen::GetUrmaTaskOpcode(task.op);
            Ptr<UbWqe> wqe =
                ubFunc->CreateWqe(task.sourceNode, task.destNode, task.dataSize, task.taskId, type);
            if (task.atomicOptions)
            {
                wqe->SetAtomicOptions(*task.atomicOptions);
            }
            ubFunc->PushWqeToJetty(wqe, m_jettyNum);
        }
        m_jettyNum++; // m_jettyNum 在client里是唯一的，不重复的
    }
    else
    {
        NS_ASSERT_MSG(0, "UbTransactionOpcode Not Exist");
    }
}

void
UbApp::CompleteComputeTask(uint32_t taskId)
{
    UbTrafficGen::Get()->OnComputeTaskCompleted(taskId);
}

void
UbApp::OnTaskCompleted(uint32_t taskId, uint32_t jettyNum)
{
    Ptr<UbController> controller =
        GetNode() == nullptr ? nullptr : GetNode()->GetObject<UbController>();
    const Time delay = controller == nullptr
                           ? NanoSeconds(0)
                           : controller->GetInitiatorProtocolCompletionVisibilityDelay();
    if (delay.IsStrictlyPositive())
    {
        const auto key = std::make_pair(taskId, jettyNum);
        auto it = m_completionVisibilityEvents.find(key);
        if (it != m_completionVisibilityEvents.end())
        {
            Simulator::Cancel(it->second);
        }
        m_completionVisibilityEvents[key] =
            Simulator::Schedule(delay, &UbApp::OnTaskCompletedVisible, this, taskId, jettyNum);
        return;
    }
    OnTaskCompletedVisible(taskId, jettyNum);
}

void
UbApp::OnTaskCompletedVisible(uint32_t taskId, uint32_t jettyNum)
{
    m_completionVisibilityEvents.erase(std::make_pair(taskId, jettyNum));
    Ptr<Node> node = GetNode();
    if (node == nullptr)
    {
        UbTrafficGen::Get()->OnTaskCompleted(taskId);
        return;
    }
    NS_LOG_FUNCTION(this << taskId);
    NS_LOG_INFO("WQE Completes, jettyNum: " << jettyNum << " taskId: " << taskId);
    WqeTaskCompletesNotify(node->GetId(), jettyNum, taskId);
    NS_LOG_INFO("[APPLICATION INFO] taskId: " << taskId << ",finish time:"
                                              << Simulator::Now().GetNanoSeconds() << "ns");
    if (m_cqeEnabled && m_transportMode == TransportMode::CTP)
    {
        auto metaIt = m_readCompletionMeta.find(taskId);
        if (metaIt != m_readCompletionMeta.end())
        {
            Ptr<UbController> controller = node->GetObject<UbController>();
            if (controller != nullptr && controller->GetCtpTransportService() != nullptr)
            {
                UbCtpEntityKey key{.srcEntityId = m_localEntityId,
                                   .dstNodeId = metaIt->second.dstNodeId,
                                   .dstEntityId = m_peerEntityId,
                                   .vl = metaIt->second.vl};
                controller->GetCtpTransportService()->SendCompletion(key, UINT32_MAX);
            }
            m_readCompletionMeta.erase(metaIt);
        }
    }
    if (m_transportMode == TransportMode::RTP)
    {
        Ptr<UbController> controller = node->GetObject<UbController>();
        if (controller != nullptr && !controller->IsDisposing() &&
            controller->GetUbFunction() != nullptr)
        {
            Ptr<UbFunction> function = controller->GetUbFunction();
            UbJettyLifetime lifetime = UbJettyLifetime::REUSABLE;
            const bool destroyTaskScopedJetty = m_enableTaskScopedJettyDestroy &&
                                                function->TryGetJettyLifetime(jettyNum, lifetime) &&
                                                lifetime == UbJettyLifetime::TASK_SCOPED;
            if (destroyTaskScopedJetty || m_enablePlannedTpConnectionDestroy)
            {
                UbTrafficGen::Get()->OnTaskCompleted(taskId,
                                                     this,
                                                     jettyNum,
                                                     destroyTaskScopedJetty,
                                                     m_enablePlannedTpConnectionDestroy);
                return;
            }
        }
    }
    UbTrafficGen::Get()->OnTaskCompleted(taskId);
}

void
UbApp::CleanupCompletedTask(uint32_t taskId,
                            uint32_t jettyNum,
                            bool destroyTaskScopedJetty,
                            bool releasePlannedTpBinding,
                            const std::vector<UbLifecycleResourceIdentity>& plannedTpConnections)
{
    if (m_transportMode == TransportMode::RTP)
    {
        Ptr<UbTransaction> transaction = GetNode()->GetObject<UbController>()->GetUbTransaction();
        if (releasePlannedTpBinding)
        {
            transaction->ReleaseCompletedJettyTransportBinding(jettyNum,
                                                               !plannedTpConnections.empty());
        }

        Ptr<UbFunction> function = GetNode()->GetObject<UbController>()->GetUbFunction();
        UbJettyLifetime lifetime = UbJettyLifetime::REUSABLE;
        if (destroyTaskScopedJetty && function->TryGetJettyLifetime(jettyNum, lifetime) &&
            lifetime == UbJettyLifetime::TASK_SCOPED)
        {
            const UbDestroyStatus status =
                function->DestroyJetty(jettyNum, UbDestroyReason::PROTOCOL_COMPLETE);
            NS_ABORT_MSG_IF(status == UbDestroyStatus::REJECTED,
                            "Task-scoped Jetty cleanup was rejected for task " << taskId);
        }

        Ptr<TpConnectionManager> manager = GetNode()->GetObject<UbController>()->GetTpConnManager();
        for (const auto& identity : plannedTpConnections)
        {
            const UbDestroyStatus status =
                manager->DestroyConnection(identity, UbDestroyReason::PROTOCOL_COMPLETE);
            NS_ABORT_MSG_IF(status == UbDestroyStatus::REJECTED,
                            "Planned TP connection cleanup rejected a stale identity for task "
                                << taskId);
        }
    }
}

void
UbApp::OnTestTaskCompleted(uint32_t taskId, uint32_t jettyNum)
{
    NS_LOG_FUNCTION(this << taskId);
    NS_LOG_INFO("WQE Completes, jettyNum:" << jettyNum << " taskId:" << taskId);
    WqeTaskCompletesNotify(GetNode()->GetId(), jettyNum, taskId);
    NS_LOG_INFO("[APPLICATION INFO] taskId:" << taskId << ",finish time:"
                                             << Simulator::Now().GetNanoSeconds() << "ns");
    Ptr<UbFunction> ubFunc = GetNode()->GetObject<UbController>()->GetUbFunction();
    UbTrafficGen::Get()->OnTaskCompleted(taskId);
}

void
UbApp::OnMemTaskCompleted(uint32_t taskId)
{
    NS_LOG_FUNCTION(this << taskId);
    NS_LOG_INFO("MEM Task Completes, taskId: " << taskId);
    MemTaskCompletesNotify(GetNode()->GetId(), taskId);
    NS_LOG_INFO("[APPLICATION INFO] taskId: " << taskId << ",finish time:"
                                              << Simulator::Now().GetNanoSeconds() << "ns");
    UbTrafficGen::Get()->OnTaskCompleted(taskId);
}

void
UbApp::MemTaskStartsNotify(uint32_t nodeId, uint32_t taskId)
{
    m_traceMemTaskStartsNotify(nodeId, taskId);
}

void
UbApp::MemTaskCompletesNotify(uint32_t nodeId, uint32_t taskId)
{
    m_traceMemTaskCompletesNotify(nodeId, taskId);
}

void
UbApp::ComputeTaskQueuedNotify(uint32_t nodeId, uint32_t taskId)
{
    m_traceComputeTaskQueuedNotify(nodeId, taskId);
}

void
UbApp::ComputeTaskStartsNotify(uint32_t nodeId, uint32_t taskId)
{
    m_traceComputeTaskStartsNotify(nodeId, taskId);
}

void
UbApp::ComputeTaskCompletesNotify(uint32_t nodeId, uint32_t taskId)
{
    m_traceComputeTaskCompletesNotify(nodeId, taskId);
}

void
UbApp::WqeTaskStartsNotify(uint32_t nodeId, uint32_t jettyNum, uint32_t taskId)
{
    m_traceWqeTaskStartsNotify(nodeId, jettyNum, taskId);
}

void
UbApp::WqeTaskCompletesNotify(uint32_t nodeId, uint32_t jettyNum, uint32_t taskId)
{
    m_traceWqeTaskCompletesNotify(nodeId, jettyNum, taskId);
}

// ============================ KV-push protocol ============================

Ptr<UbPort>
UbApp::FirstUbPort() const
{
    Ptr<Node> node = GetNode();
    if (node == nullptr)
    {
        return nullptr;
    }
    for (uint32_t i = 0; i < node->GetNDevices(); ++i)
    {
        Ptr<UbPort> port = DynamicCast<UbPort>(node->GetDevice(i));
        if (port != nullptr)
        {
            return port;
        }
    }
    return nullptr;
}

bool
UbApp::EnqueueKvFrame(Ptr<UbPort> port,
                      uint32_t dstNode,
                      uint8_t vl,
                      const UbKvHeader& kv,
                      uint32_t payloadBytes)
{
    if (port == nullptr)
    {
        return false;
    }
    Ptr<Packet> packet = Create<Packet>(payloadBytes);
    packet->AddHeader(kv);
    UbCna16NetworkHeader cnaHeader;
    cnaHeader.SetScna(static_cast<uint16_t>(utils::NodeIdToCna16(GetNode()->GetId())));
    cnaHeader.SetDcna(static_cast<uint16_t>(utils::NodeIdToCna16(dstNode)));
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
    Ptr<UbController> controller = GetNode()->GetObject<UbController>();
    Ptr<UbCtpTransportService> service =
        controller != nullptr ? controller->GetCtpTransportService() : nullptr;
    if (service == nullptr)
    {
        return false;
    }
    return service->SendRawFrame(packet, port->GetIfIndex(), vl);
}

uint32_t
UbApp::KvTotalSeq(const KvRxTask& rx)
{
    return static_cast<uint32_t>((rx.expected + 4095) / 4096);
}

bool
UbApp::KvCcEnabled()
{
    static const bool enabled = []() {
        BooleanValue cc;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_CC", cc) && cc.Get();
    }();
    return enabled;
}

bool
UbApp::KvNodeCreditEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_NODE_CREDIT", on) && on.Get();
    }();
    return enabled;
}

bool
UbApp::KvIpqcnEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_IPQCN", on) && on.Get();
    }();
    return enabled;
}

uint32_t
UbApp::KvQpn(const UbTrafficGen::RuntimeTask& task)
{
    const auto key = std::make_tuple(task.destNode, task.srcPortId, task.dstPortId, task.priority);
    std::vector<uint32_t>& group = m_kvQpns[key];
    // QPs are created one per request: a group's QPNs then interleave with the other groups'
    // (the requests are issued round robin over the groups), so a round robin over QPNs at the
    // 1825 spreads the doorbells over the ASU ports instead of sweeping them one after another.
    if (group.size() < m_kvQpsPerPort)
    {
        group.push_back(m_kvNextQpn++);
    }
    // Load balance: the QP with the fewest bytes in flight; ties go round robin over the group.
    uint32_t& rr = m_kvQpRr[key];
    size_t best = rr % group.size();
    for (size_t k = 0; k < group.size(); ++k)
    {
        const size_t idx = (best + k) % group.size();
        if (m_kvQpInflight[group[idx]] < m_kvQpInflight[group[best]])
        {
            best = idx;
        }
    }
    rr = static_cast<uint32_t>((best + 1) % group.size());
    m_kvQpInflight[group[best]] += task.dataSize;
    m_kvQpTaskBytes[task.taskId] = task.dataSize;
    return group[best];
}

void
UbApp::SendKvAck(const UbKvHeader& data, uint32_t asuNode, uint16_t dstPort)
{
    // Addressed like the request of the QP (same destination port, QPN, VL), so it reaches
    // the 1825 that doorbelled the WQE; the 1825 turns it into the 1815e's ack.
    UbKvHeader kv;
    kv.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_ACK));
    kv.SetVl(data.GetVl());
    kv.SetLength(data.GetLength());
    kv.SetTaskId(data.GetTaskId());
    kv.SetOffset(data.GetOffset());
    kv.SetSeq(data.GetSeq());
    kv.SetQpn(data.GetQpn());
    kv.SetDstPort(dstPort);
    if (!EnqueueKvFrame(FirstUbPort(), asuNode, data.GetVl(), kv, 0))
    {
        NS_LOG_WARN("KV ACK enqueue failed for task " << data.GetTaskId());
    }
}

void
UbApp::SendKvCnp(uint32_t taskId)
{
    const auto it = m_kvRxTasks.find(taskId);
    if (it == m_kvRxTasks.end())
    {
        return;
    }
    KvRxTask& rx = it->second;
    UbKvHeader kv;
    kv.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_CNP));
    kv.SetVl(rx.vl);
    kv.SetTaskId(taskId);
    kv.SetQpn(rx.qpn);
    kv.SetDstPort(rx.dstPort);
    kv.SetSeq(taskId);
    if (!EnqueueKvFrame(FirstUbPort(), rx.destNode, rx.vl, kv, 0))
    {
        NS_LOG_WARN("KV CNP enqueue failed for task " << taskId);
    }
    rx.lastCnpTime = Simulator::Now();
}

void
UbApp::SendKvCqe(uint32_t taskId)
{
    const auto it = m_kvRxTasks.find(taskId);
    if (it == m_kvRxTasks.end())
    {
        return;
    }
    KvRxTask& rx = it->second;
    UbKvHeader kv;
    kv.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_CQE));
    kv.SetVl(rx.vl);
    kv.SetLength(static_cast<uint32_t>(rx.expected));
    kv.SetTaskId(taskId);
    kv.SetQpn(rx.qpn);
    kv.SetDstPort(rx.dstPort);
    kv.SetSeq(taskId);
    if (!EnqueueKvFrame(FirstUbPort(), rx.destNode, rx.vl, kv, 0))
    {
        NS_LOG_WARN("KV CQE enqueue failed for task " << taskId);
    }
}

void
UbApp::QueueKvReadRequest(const UbTrafficGen::RuntimeTask& task)
{
    const auto group = std::make_tuple(task.destNode, task.srcPortId, task.dstPortId, task.priority);
    m_kvSendQueues[task.priority][group].push_back(task);
    if (!m_kvSendEvent.IsPending())
    {
        // Deferred to the end of the current instant so that a burst of posted WQEs is queued
        // on all its QP groups before the round robin starts.
        m_kvSendEvent = Simulator::Schedule(Time(0), &UbApp::PumpKvSendQueues, this);
    }
}

void
UbApp::PumpKvSendQueues()
{
    while (!m_kvSendQueues.empty())
    {
        const auto priIt = m_kvSendQueues.begin();
        auto& groups = priIt->second;
        auto it = groups.upper_bound(m_kvLastServedGroup[priIt->first]);
        if (it == groups.end())
        {
            it = groups.begin();
        }
        const UbTrafficGen::RuntimeTask task = it->second.front();
        it->second.pop_front();
        m_kvLastServedGroup[priIt->first] = it->first;
        if (it->second.empty())
        {
            groups.erase(it);
        }
        if (groups.empty())
        {
            m_kvSendQueues.erase(priIt);
        }
        SendKvReadRequest(task);
    }
}

void
UbApp::SendKvReadRequest(const UbTrafficGen::RuntimeTask& task)
{
    KvRxTask& rx = m_kvRxTasks[task.taskId];
    rx = KvRxTask{};
    rx.expected = task.dataSize;
    rx.destNode = task.destNode;
    rx.vl = task.priority;
    rx.qpn = KvQpn(task);
    rx.dstPort = task.hasDstPortId ? static_cast<uint16_t>(task.dstPortId) : 0xFFFF;
    rx.startPs = Simulator::Now().GetPicoSeconds();
    m_kvCompleted.erase(task.taskId);
    SendKvReadRange(task.taskId, KvTotalSeq(rx));
}

void
UbApp::SendKvReadRange(uint32_t taskId, uint32_t endSeq)
{
    const auto it = m_kvRxTasks.find(taskId);
    if (it == m_kvRxTasks.end() || m_kvCompleted.count(taskId) != 0)
    {
        return;
    }
    KvRxTask& rx = it->second;
    if (endSeq <= rx.baseSeq)
    {
        return;
    }
    const uint64_t offset = static_cast<uint64_t>(rx.baseSeq) * 4096;
    const uint64_t holeEnd = static_cast<uint64_t>(endSeq) * 4096;
    UbKvHeader kv;
    kv.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_READ_REQ));
    kv.SetVl(rx.vl);
    kv.SetLength(static_cast<uint32_t>((holeEnd < rx.expected ? holeEnd : rx.expected) - offset));
    kv.SetTaskId(taskId);
    // The request header names a batch: kvAddr[63:48] = IOs in the batch, the rest the address.
    kv.SetKvAddr((static_cast<uint64_t>(m_kvBatchCount) << 48) | static_cast<uint64_t>(taskId) * 4096ULL | offset);
    kv.SetOffset(static_cast<uint32_t>(offset));
    kv.SetSeq(taskId);
    kv.SetQpn(rx.qpn);
    kv.SetDstPort(rx.dstPort);

    if (!EnqueueKvFrame(FirstUbPort(), rx.destNode, rx.vl, kv, 0))
    {
        NS_LOG_WARN("KV READ request enqueue failed for task " << taskId);
    }
    ArmKvIdleTimer(taskId);
}

void
UbApp::ArmKvIdleTimer(uint32_t taskId)
{
    const auto it = m_kvRxTasks.find(taskId);
    if (it == m_kvRxTasks.end())
    {
        return;
    }
    KvRxTask& rx = it->second;
    if (!m_kvReReadEnabled)
    {
        // No re-read: one timer per WQE reports it if its first data has not arrived in time.
        if (!rx.idleTimer.IsPending())
        {
            rx.idleTimer = Simulator::Schedule(m_kvRequestTimeout, &UbApp::OnKvRequestTimeout, this,
                                               taskId);
        }
        return;
    }
    if (rx.idleTimer.IsPending())
    {
        rx.idleTimer.Cancel();
    }
    const uint32_t shift = rx.retries < 3 ? rx.retries : 3;
    const Time base = rx.baseSeq == 0 && rx.outOfOrder.empty() ? m_kvRequestTimeout
                                                               : m_kvRetransmitTimeout;
    const Time rto = NanoSeconds(base.GetNanoSeconds() * (1u << shift));
    rx.idleTimer = Simulator::Schedule(rto, &UbApp::OnKvIdleTimeout, this, taskId);
}

void
UbApp::ArmKvHoleTimer(uint32_t taskId)
{
    if (!m_kvReReadEnabled)
    {
        return;
    }
    const auto it = m_kvRxTasks.find(taskId);
    if (it == m_kvRxTasks.end() || it->second.holeTimer.IsPending())
    {
        return;
    }
    it->second.holeTimer =
        Simulator::Schedule(m_kvHoleTimeout, &UbApp::OnKvHoleTimeout, this, taskId);
}

void
UbApp::OnKvIdleTimeout(uint32_t taskId)
{
    KvReread(taskId);
}

void
UbApp::OnKvHoleTimeout(uint32_t taskId)
{
    KvReread(taskId);
}

void
UbApp::OnKvRequestTimeout(uint32_t taskId)
{
    const auto it = m_kvRxTasks.find(taskId);
    if (it == m_kvRxTasks.end() || m_kvCompleted.count(taskId) != 0 || it->second.baseSeq != 0 ||
        !it->second.outOfOrder.empty())
    {
        return; // complete, or its data has started to arrive
    }
    ++m_kvRequestTimeouts;
    if (m_kvRequestTimeouts <= KvTimeoutErrorPrintLimit)
    {
        utils::UbUtils::Get()->PrintTimestamp(
            "[kv] task " + std::to_string(taskId) + ": no data within " +
            std::to_string(m_kvRequestTimeout.GetMicroSeconds()) +
            "us of its request; not re-read (KvReReadEnabled is false)");
    }
}

void
UbApp::KvReread(uint32_t taskId)
{
    const auto it = m_kvRxTasks.find(taskId);
    if (it == m_kvRxTasks.end() || m_kvCompleted.count(taskId) != 0)
    {
        return;
    }
    KvRxTask& rx = it->second;
    const uint32_t endSeq = !m_kvRereadWholeTail && !rx.outOfOrder.empty()
                                ? *rx.outOfOrder.begin()
                                : KvTotalSeq(rx);
    if (endSeq <= rx.baseSeq)
    {
        return;
    }
    const auto lastData = m_kvQpLastData.find(rx.qpn);
    if (rx.baseSeq == 0 && rx.outOfOrder.empty() && lastData != m_kvQpLastData.end() &&
        Simulator::Now() - lastData->second < m_kvRequestTimeout)
    {
        ArmKvIdleTimer(taskId); // this QP is still delivering: the WQE is queued for credit
        return;
    }
    if (rx.retries >= m_kvMaxRetransmits)
    {
        utils::UbUtils::Get()->PrintTimestamp(
            "[kv] task " + std::to_string(taskId) + " gave up after " +
            std::to_string(rx.retries) + " re-reads without progress");
        return;
    }
    ++rx.retries;
    ++rx.rereads;
    m_traceKvTaskRereadNotify(GetNode()->GetId(), taskId, rx.qpn, rx.baseSeq, endSeq);
    SendKvReadRange(taskId, endSeq);
}

void
UbApp::HandleKvFrame(Ptr<Packet> frame,
                     uint32_t sourceNodeId,
                     uint32_t inPort,
                     bool fecn)
{
    if (frame == nullptr)
    {
        return;
    }
    UbKvHeader kv;
    frame->RemoveHeader(kv);
    const uint32_t taskId = kv.GetTaskId();
    switch (static_cast<KvOpcode>(kv.GetOpcode()))
    {
    case KvOpcode::KV_READ_REQ:
    {
        // ASU: the request arrives; run the SSD read then actively push the data.
        KvPushTask push;
        push.taskId = taskId;
        push.dstNode = sourceNodeId;
        push.vl = kv.GetVl();
        push.remaining = kv.GetLength();
        push.offset = kv.GetOffset();
        m_kvPushTasks[taskId] = push;
        Ptr<UbController> controller = GetNode()->GetObject<UbController>();
        Ptr<UbSsd> ssd = controller != nullptr ? controller->GetUbSsd() : nullptr;
        if (ssd != nullptr)
        {
            ssd->SubmitRead(taskId,
                            kv.GetLength(),
                            MakeCallback(&UbApp::StartKvPush, this, taskId),
                            true);
        }
        else
        {
            Simulator::Schedule(MicroSeconds(50), &UbApp::StartKvPush, this, taskId);
        }
        break;
    }
    case KvOpcode::KV_CREDIT:
    {
        // ASU: the 1825 returned push credit; resume every push waiting on this flow.
        m_kvPushCredits[{sourceNodeId, kv.GetVl()}] += static_cast<int64_t>(kv.GetKvAddr());
        std::vector<uint32_t> pending;
        for (const auto& [id, push] : m_kvPushTasks)
        {
            if (push.dstNode == sourceNodeId && push.vl == kv.GetVl())
            {
                pending.push_back(id);
            }
        }
        for (const uint32_t id : pending)
        {
            PumpKvPush(id);
        }
        break;
    }
    case KvOpcode::KV_DATA:
    {
        // Hardware ack of the RDMA write: the requester's NIC acknowledges every data frame,
        // whatever the application then does with it (duplicate, late, complete).
        {
            const auto rxIt = m_kvRxTasks.find(taskId);
            SendKvAck(kv, sourceNodeId, rxIt != m_kvRxTasks.end() ? rxIt->second.dstPort : kv.GetDstPort());
        }
        const auto it = m_kvRxTasks.find(taskId);
        if (it == m_kvRxTasks.end() || m_kvCompleted.count(taskId) != 0)
        {
            break;
        }
        KvRxTask& rx = it->second;
        if (fecn && (KvCcEnabled() || KvIpqcnEnabled() || KvNodeCreditEnabled()) &&
            Simulator::Now() - rx.lastCnpTime >= m_kvCnpInterval)
        {
            SendKvCnp(taskId);
        }
        if (fecn && std::getenv("KVDBG_NP"))
        {
            utils::UbUtils::KvQpRateNotify(GetNode()->GetId(), 0, 0, "NPFECN", 0);
        }
        const uint32_t seq = kv.GetSeq();
        if (seq < rx.baseSeq || !rx.outOfOrder.insert(seq).second)
        {
            break;
        }
        m_kvQpLastData[rx.qpn] = Simulator::Now();
        if (rx.outOfOrder.erase(rx.baseSeq) == 0)
        {
            ArmKvHoleTimer(taskId);
            break;
        }
        ++rx.baseSeq;
        while (rx.outOfOrder.erase(rx.baseSeq) > 0)
        {
            ++rx.baseSeq;
        }
        rx.retries = 0;
        if (rx.holeTimer.IsPending())
        {
            rx.holeTimer.Cancel();
        }
        if (rx.baseSeq >= KvTotalSeq(rx))
        {
            rx.idleTimer.Cancel();
            if (m_kvCompleted.insert(taskId).second)
            {
                const auto charged = m_kvQpTaskBytes.find(taskId);
                if (charged != m_kvQpTaskBytes.end())
                {
                    m_kvQpInflight[rx.qpn] = m_kvQpInflight[rx.qpn] >= charged->second
                                                ? m_kvQpInflight[rx.qpn] - charged->second
                                                : 0;
                    m_kvQpTaskBytes.erase(charged);
                }
                m_traceKvTaskCompletesNotify(GetNode()->GetId(),
                                             taskId,
                                             rx.qpn,
                                             static_cast<uint32_t>(rx.expected),
                                             rx.startPs,
                                             rx.rereads);
                UbTrafficGen::Get()->OnTaskCompleted(taskId);
            }
        }
        else
        {
            if (!rx.outOfOrder.empty())
            {
                ArmKvHoleTimer(taskId);
            }
            ArmKvIdleTimer(taskId);
        }
        break;
    }
    case KvOpcode::KV_CQE:
    {
        // The 1815e's completion: data still missing means it is lost on the way; wait, then re-read.
        const auto it = m_kvRxTasks.find(taskId);
        if (it != m_kvRxTasks.end() && m_kvCompleted.count(taskId) == 0)
        {
            ArmKvHoleTimer(taskId);
        }
        break;
    }
    }
}

void
UbApp::StartKvPush(uint32_t taskId)
{
    PumpKvPush(taskId);
}

void
UbApp::PumpKvPush(uint32_t taskId)
{
    const auto it = m_kvPushTasks.find(taskId);
    if (it == m_kvPushTasks.end())
    {
        return;
    }
    KvPushTask& push = it->second;
    Ptr<UbPort> port = FirstUbPort();
    if (port == nullptr)
    {
        return;
    }
    int64_t& credit = m_kvPushCredits[{push.dstNode, push.vl}];
    while (push.remaining > 0)
    {
        const uint32_t frameBytes = static_cast<uint32_t>(std::min<uint64_t>(push.remaining, 4096));
        if (credit < static_cast<int64_t>(frameBytes))
        {
            return; // wait for the next KV_CREDIT
        }
        UbKvHeader kv;
        kv.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_DATA));
        kv.SetVl(push.vl);
        kv.SetLength(frameBytes);
        kv.SetTaskId(taskId);
        kv.SetOffset(push.offset);
        kv.SetSeq(push.offset / 4096);
        if (!EnqueueKvFrame(port, push.dstNode, push.vl, kv, frameBytes))
        {
            Simulator::Schedule(MicroSeconds(1), &UbApp::PumpKvPush, this, taskId);
            return;
        }
                credit -= static_cast<int64_t>(frameBytes);
        push.offset += frameBytes;
        push.remaining -= frameBytes;
    }
    // Whole WQE pushed: notify the NPU (completion signal) and free the push slot.
    UbKvHeader done;
    done.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_DONE));
    done.SetVl(push.vl);
    done.SetTaskId(taskId);
    done.SetLength(0);
    EnqueueKvFrame(port, push.dstNode, push.vl, done, 0);
    m_kvPushTasks.erase(it);
}

} // namespace ns3
