// SPDX-License-Identifier: GPL-2.0-only
#include "ub-controller.h"
#include <ns3/log.h>
#include <algorithm>
#include <limits>
#include <set>
#include "protocol/ub-transport.h"
#include "protocol/ub-transaction.h"
#include "ns3/ub-ldst-endpoint.h"
#include "ns3/ub-network-address.h"
#include "ns3/ub-utils.h"

using namespace utils;
namespace ns3 {

NS_LOG_COMPONENT_DEFINE("UbController");
NS_OBJECT_ENSURE_REGISTERED(UbController);

TypeId UbController::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::UbController")
            .SetParent<Object>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbController>()
            .AddAttribute(
                "InitiatorProtocolDispatchDelay",
                "Delay between synchronous WQE admission and the first transport dispatch.",
                TimeValue(NanoSeconds(0)),
                MakeTimeAccessor(&UbController::m_initiatorProtocolDispatchDelay),
                MakeTimeChecker(TimeStep(0)))
            .AddAttribute(
                "InitiatorProtocolCompletionVisibilityDelay",
                "Delay between protocol completion and initiator application visibility.",
                TimeValue(NanoSeconds(0)),
                MakeTimeAccessor(&UbController::m_initiatorProtocolCompletionVisibilityDelay),
                MakeTimeChecker(TimeStep(0)))
            .AddAttribute("KvBigIoThresholdBytes",
                           "1815e request queue: a request of at least this many bytes is a big IO: "
                           "it needs its chain's credit and the global credit, and leaves its chain "
                           "for the global chain when only the global credit is short. Smaller "
                           "requests need its chain's credit only.",
                           UintegerValue(128 * 1024),
                           MakeUintegerAccessor(&UbController::m_kvBigIoThresholdBytes),
                           MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvChainCreditBytes",
                           "1815e request queue: size of the credit each chain starts with (bytes): "
                           "one per requester node, or per QP with scheme 1. A request is read from "
                           "the SSD only once its chain's credit covers it, and the credit comes "
                           "back per 4KB unit once the 1825 acknowledges that unit's data to "
                           "the requester. Scheme 1 grows a shrunk "
                           "credit back up to this size.",
                           UintegerValue(2 * 1024 * 1024),
                           MakeUintegerAccessor(&UbController::m_kvChainCreditBytes),
                           MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvBigCreditBytes",
                           "1815e request queue: size of the global credit all big IOs share on top "
                           "of their chain's credit (bytes); it comes back as their data leaves the 1815e.",
                           UintegerValue(8 * 1024 * 1024),
                           MakeUintegerAccessor(&UbController::m_kvBigCreditBytes),
                           MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvSsdReadUnitBytes",
                           "1815e request queue: an IO is read from the SSD in units of this many "
                           "bytes, all issued at once; the IO enters its VL queue once every unit "
                           "is back.",
                           UintegerValue(4096),
                           MakeUintegerAccessor(&UbController::m_kvSsdReadUnitBytes),
                           MakeUintegerChecker<uint64_t>(512, 1 << 20))
            .AddAttribute("KvSsdQueueBytes",
                           "1815e request queue: with the in-flight cap, bytes of this 1815e's IOs "
                           "handed to the SSD or back but not pushed yet are kept within this. The "
                           "IOs wait per requester and are handed to the SSD round robin over the "
                           "requesters, at most KvSsdReadAheadUnits units of an IO at a time (one "
                           "unit leaves the 1815e's queue as one is pushed). 0: every IO's units are "
                           "issued at its start, in arrival order; unbounded with the per-QP DCQCN "
                           "chains, whose credit is the limit.",
                           UintegerValue(0),
                           MakeUintegerAccessor(&UbController::m_kvSsdQueueBytes),
                           MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvSsdReadAheadUnits",
                           "1815e request queue: with the in-flight cap, the most SSD units of one "
                           "IO read but not back yet; a unit is handed to the SSD as one comes back "
                           "(as one is pushed, with KvSsdQueueBytes). 0: every unit is issued at "
                           "the IO's start; unbounded with the per-QP DCQCN chains.",
                           UintegerValue(0),
                           MakeUintegerAccessor(&UbController::m_kvSsdReadAheadUnits),
                           MakeUintegerChecker<uint32_t>())
            .AddAttribute("KvEgressIoBurstBytes",
                           "1815e request queue: DWRR quantum of each VL on the 1815e's ports, "
                           "bytes. One IO is served back to back before another VL gets the port "
                           "as long as this covers it; 0 keeps the frame-level interleave.",
                           UintegerValue(2 * 1024 * 1024),
                           MakeUintegerAccessor(&UbController::m_kvEgressIoBurstBytes),
                           MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvChargePerUnit",
                          "1815e request queue: an IO takes its credit one 4KB unit at a time (one "
                          "unit to start, one more per unit as it leaves, or as it is handed to the "
                          "SSD with the in-flight cap's gate or the per-QP DCQCN chains) instead of "
                          "its whole length when it starts. The credit then bounds the IO's "
                          "unacknowledged bytes (credit / round trip paces it) and may be smaller "
                          "than the IO, down to nothing: an IO whose credit is used up waits with "
                          "its next unit until the 1825 acknowledges earlier units.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbController::m_kvChargePerUnit),
                          MakeBooleanChecker())
            .AddAttribute("KvNodeCredit",
                          "1815e request queue: node credit. The 1825 only signals congestion (a "
                          "CNP of the node's QPs); the 1815e keeps a DCQCN sending rate per requester "
                          "node as the CTP does and sizes the node's credit itself: "
                          "curcredit = tpgcwnd * KvNandCycle / round trip / 2 (tpgcwnd = rate * "
                          "round trip), at most KvCcMaxCreditBytes; IOs below curcredit / "
                          "(KvNodeBeta + 1) share KvCcCreditBaseBytes + curcredit per unit, larger "
                          "IOs take the global big-IO credit only. KvNodeAlpha scales curcredit.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbController::m_kvNodeCredit),
                          MakeBooleanChecker())
            .AddAttribute("KvNodeAlpha",
                          "1815e node credit: multiplier on the credit of KvNodeCredit.",
                          DoubleValue(1.0),
                          MakeDoubleAccessor(&UbController::m_kvNodeAlpha),
                          MakeDoubleChecker<double>(0.0))
            .AddAttribute("KvNodeBeta",
                          "1815e node credit: largeioth, the size from which an IO is big, is "
                          "curcredit / (KvNodeBeta + 1).",
                          DoubleValue(1.0),
                          MakeDoubleAccessor(&UbController::m_kvNodeBeta),
                          MakeDoubleChecker<double>(0.0))
            .AddAttribute("KvNodeCnpPeriod",
                          "1815e node credit: the least time between two rate cuts of one requester "
                          "node. Its QPs each report congestion; the reports within that time count "
                          "as one. Zero cuts on every report.",
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UbController::m_kvNodeCnpPeriod),
                          MakeTimeChecker())
            .AddAttribute("KvCcMaxCreditBytes",
                          "1815e node credit: read_ccmax_credit, the most curcredit may be.",
                          UintegerValue(4 * 1024 * 1024),
                          MakeUintegerAccessor(&UbController::m_kvCcMaxCreditBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvCcCreditBaseBytes",
                          "1815e node credit: readcc_credit_base, added to curcredit as the node's credit.",
                          UintegerValue(16 * 1024),
                          MakeUintegerAccessor(&UbController::m_kvCcCreditBaseBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvNandCycle",
                          "1815e node credit: readnandcycle, one read cycle of the SSD's NAND.",
                          TimeValue(MicroSeconds(73)),
                          MakeTimeAccessor(&UbController::m_kvNandCycle),
                          MakeTimeChecker())
            .AddAttribute("KvNodeInitRtt",
                          "1815e node credit: round trip assumed until the node's first acknowledged unit.",
                          TimeValue(MicroSeconds(5)),
                          MakeTimeAccessor(&UbController::m_kvNodeInitRtt),
                          MakeTimeChecker())
            .AddAttribute("KvInflightShareBps",
                          "1815e in-flight cap (UB_KV_INFLIGHT_CAP): the part of the requester's "
                          "port this 1815e may fill (a NPU's 200Gbps port, 4 ASUs: 50Gbps); times "
                          "the unloaded round trip is the bytes it may have on the way to the "
                          "requester.",
                          DataRateValue(DataRate("50Gbps")),
                          MakeDataRateAccessor(&UbController::m_kvInflightShareBps),
                          MakeDataRateChecker())
            .AddAttribute("KvInflightMarginBytes",
                          "1815e in-flight cap: bytes on the way to the requester in excess of "
                          "share * round trip. One switch ingress queue holds the capped flows of "
                          "every 1815e and NPU, so their margins must stay below its PFC threshold.",
                          UintegerValue(2 * 1024),
                          MakeUintegerAccessor(&UbController::m_kvInflightMarginBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvRttBaseWindow",
                          "1815e in-flight cap: length of the window whose least push-to-ack round "
                          "trip is taken as the unloaded one (kept for two windows).",
                          TimeValue(MilliSeconds(1)),
                          MakeTimeAccessor(&UbController::m_kvRttBaseWindow),
                          MakeTimeChecker())
            .AddAttribute("KvAckPortBps",
                          "1815e ack credit (UB_KV_ACK_CREDIT): the requester's port rate, shared "
                          "by the 1815es that send to it.",
                          DataRateValue(DataRate("200Gbps")),
                          MakeDataRateAccessor(&UbController::m_kvAckPortBps),
                          MakeDataRateChecker())
            .AddAttribute("KvAckAlphaInit",
                          "1815e ack credit: alpha until the first growth, and the least it is cut to.",
                          DoubleValue(1.0 / 256.0),
                          MakeDoubleAccessor(&UbController::m_kvAckAlphaInit),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("KvAckAlphaGrow",
                          "1815e ack credit: alpha is multiplied by this every KvAckAlphaTimer "
                          "without congestion, up to 1.",
                          DoubleValue(2.0),
                          MakeDoubleAccessor(&UbController::m_kvAckAlphaGrow),
                          MakeDoubleChecker<double>(1.0))
            .AddAttribute("KvAckAlphaTimer",
                          "1815e ack credit: time between two growths of alpha.",
                          TimeValue(MilliSeconds(1)),
                          MakeTimeAccessor(&UbController::m_kvAckAlphaTimer),
                          MakeTimeChecker())
            .AddAttribute("KvAckTimeout",
                          "1815e ack credit: units of a requester are in flight and none was "
                          "acknowledged for this long: the way to the requester is congested.",
                          TimeValue(MicroSeconds(5)),
                          MakeTimeAccessor(&UbController::m_kvAckTimeout),
                          MakeTimeChecker())
            .AddAttribute("KvAckGrowUtilization",
                          "1815e ack credit: alpha grows only while the requester's port ran "
                          "below this many sixteenths of its line rate (16 = always).",
                          UintegerValue(15),
                          MakeUintegerAccessor(&UbController::m_kvAckGrowUtilization),
                          MakeUintegerChecker<uint64_t>(0, 16))
            .AddAttribute("KvFlowCycle",
                          "1815e egress by time (with UB_KV_INFLIGHT_CAP): length of one round in "
                          "which every requester NPU may push KvInflightShareBps x cycle bytes, in whole "
                          "read units and at least one unit. "
                          "A requester that used its share waits for the next round, which starts "
                          "early once every requester with data has used its share. 0 = off.",
                          TimeValue(Time(0)),
                          MakeTimeAccessor(&UbController::m_kvFlowCycle),
                          MakeTimeChecker())
            .AddAttribute("KvSsdFlowCycle",
                          "1815e SSD reads by time (with UB_KV_INFLIGHT_CAP and the paced SSD queue): "
                          "length of one round in which every requester NPU may hand "
                          "KvInflightShareBps x cycle bytes to the SSD, in whole read units and at "
                          "least one unit; its QPs take turns. A requester that used its share waits "
                          "for the next round; a round lasts the whole cycle. The in-flight cap is "
                          "not applied when the units are pushed. 0 = off.",
                          TimeValue(Time(0)),
                          MakeTimeAccessor(&UbController::m_kvSsdFlowCycle),
                          MakeTimeChecker())
            .AddAttribute("KvIoSlotGap",
                          "1815e large IOs by slot (with the paced SSD queue): time between the slots "
                          "of two flows to one NPU. An IO of at least KvIoSlotMinBytes is handed to the "
                          "SSD whole, at most one per slot of its flow; a flow's slot comes once per "
                          "(line rate / KvInflightShareBps) gaps and its offset is this node's rank "
                          "among the flows. 0 = off.",
                          TimeValue(Time(0)),
                          MakeTimeAccessor(&UbController::m_kvIoSlotGap),
                          MakeTimeChecker())
            .AddAttribute("KvIoSlotMinBytes",
                          "1815e large IOs by slot: least IO length that is read whole in its flow's "
                          "slot instead of unit by unit.",
                          UintegerValue(128 * 1024),
                          MakeUintegerAccessor(&UbController::m_kvIoSlotMinBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvNodeLineRate",
                          "1815e node credit: most a node's sending rate may grow back to.",
                          DataRateValue(DataRate("200Gbps")),
                          MakeDataRateAccessor(&UbController::m_kvNodeLineRate),
                          MakeDataRateChecker())
            .AddAttribute("KvNodeInitialRate",
                          "1815e node credit: a node's sending rate until its first congestion signal.",
                          DataRateValue(DataRate("200Gbps")),
                          MakeDataRateAccessor(&UbController::m_kvNodeInitialRate),
                          MakeDataRateChecker())
            .AddAttribute("KvNodeRateAi",
                          "1815e node credit: rate increase per timer tick (the CTP's CcRateAi).",
                          DataRateValue(DataRate("40Mbps")),
                          MakeDataRateAccessor(&UbController::m_kvNodeRateAi),
                          MakeDataRateChecker())
            .AddAttribute("KvNodeRateHai",
                          "1815e node credit: rate increase per tick once KvNodeByteThreshold bytes "
                          "were pushed without a congestion signal (the CTP's CcHyperAiRate).",
                          DataRateValue(DataRate("100Mbps")),
                          MakeDataRateAccessor(&UbController::m_kvNodeRateHai),
                          MakeDataRateChecker())
            .AddAttribute("KvNodeByteThreshold",
                          "1815e node credit: bytes without a congestion signal that turn the increase "
                          "into the hyper increase (the CTP's CcByteCounterThreshold).",
                          UintegerValue(10 * 1024 * 1024),
                          MakeUintegerAccessor(&UbController::m_kvNodeByteThreshold),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvNodeAlphaGain",
                          "1815e node credit: gain of the alpha EWMA after a congestion signal "
                          "(the CTP's CcAlphaGain).",
                          DoubleValue(1.0 / 256.0),
                          MakeDoubleAccessor(&UbController::m_kvNodeAlphaGain),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("KvNodeRateTimer",
                          "1815e node credit: period of the rate increase (the CTP's CcRateIncreaseTimer).",
                          TimeValue(MicroSeconds(55)),
                          MakeTimeAccessor(&UbController::m_kvNodeRateTimer),
                          MakeTimeChecker())
            .AddAttribute("KvChainGranularity",
                           "1815e request queue: one chain and one credit per requester node, or "
                           "one chain per (requester, QPN) sharing the node's KvChainCreditBytes "
                           "(one IO per chain per pass). Independent of whether the 1825 resizes credits.",
                           EnumValue(KV_CHAIN_NODE),
                           MakeEnumAccessor<KvChainGranularity>(&UbController::m_kvChainGranularity),
                           MakeEnumChecker(KV_CHAIN_NODE, "NODE",
                                           KV_CHAIN_QP, "QP"))
            .AddAttribute("KvQueueCheckInterval",
                           "1815e request queue: period of the thread that re-checks the chains for "
                           "work the credit-update trigger could not start.",
                           TimeValue(MicroSeconds(10)),
                           MakeTimeAccessor(&UbController::m_kvQueueCheckInterval),
                           MakeTimeChecker());
    return tid;
}

UbController::UbController()
{
    NS_LOG_FUNCTION(this);
    m_tpConnectionManager = CreateObject<TpConnectionManager>();
    m_transportChannelManager = CreateObject<UbTransportChannelManager>();
    m_transportChannelManager->Init(this);
    m_ldstEndpoint = CreateObject<UbLdstEndpoint>();
}

void UbController::CreateUbFunction()
{
    m_tpConnectionManager->SetOwnerNodeId(GetObject<Node>()->GetId());
    m_function = CreateObject<UbFunction>();
    m_function->Init(GetObject<Node>()->GetId());
    m_ldstEndpoint->Init(GetObject<Node>()->GetId());
}

void UbController::CreateUbTransaction()
{
    m_transaction = CreateObject<UbTransaction>(GetObject<Node>());
    m_transaction->SetOwnerController(this);
    NS_ABORT_MSG_IF(m_function == nullptr,
                    "UbFunction must be created before UbTransaction binding");
    m_transaction->SetFunction(PeekPointer(m_function));
    m_function->BindTransaction(m_transaction);
}

void UbController::CreateUbSsd()
{
    m_ssd = CreateObject<UbSsd>();
    m_ssd->SetNodeId(GetObject<Node>()->GetId());
}

Ptr<UbSsd> UbController::GetUbSsd()
{
    return m_ssd;
}

UbController::~UbController()
{
    NS_LOG_FUNCTION(this);
    NS_ASSERT_MSG(m_rtpTpGroups.empty(),
                  "UbController must force-clean canonical TPGs in DoDispose");
    NS_ASSERT_MSG(m_transportChannelManager == nullptr ||
                      m_transportChannelManager->GetCount() == 0,
                  "UbController must force-clean canonical TPs in DoDispose");
    m_rtpTpGroups.clear();
    m_rtpTpGroupByTpn.clear();
    m_portsByDestination.clear();
    m_ctpEntityPorts.clear();
}

void
UbController::DoDispose()
{
    m_kvQueueEvent.Cancel();
    for (auto& entry : m_kvNodeCc)
    {
        entry.second.increaseEvent.Cancel();
        entry.second.ackCheckEvent.Cancel();
        entry.second.ackGrowEvent.Cancel();
    }
    m_kvNodeCc.clear();
    m_kvChains.clear();
    m_kvBigQ.clear();
    m_kvBatchLeft.clear();
    m_disposing = true;
    m_transportChannelManager->ForceDispose();
    std::vector<UbLifecycleResourceIdentity> groups;
    groups.reserve(m_rtpTpGroups.size());
    for (const auto& [localId, group] : m_rtpTpGroups)
    {
        (void)localId;
        NS_ABORT_MSG_IF(group == nullptr,
                        "Controller canonical TPG collection contains a null owner");
        groups.push_back(group->GetLifecycleIdentity());
    }
    for (const UbLifecycleResourceIdentity& identity : groups)
    {
        const UbDestroyStatus status =
            DestroyRtpTpGroup(identity, UbDestroyReason::SIMULATION_STOP);
        NS_ABORT_MSG_IF(status != UbDestroyStatus::COMPLETED,
                        "Controller dispose failed to force-clean canonical TPG");
    }
    NS_ABORT_MSG_IF(!m_rtpTpGroups.empty() || !m_rtpTpGroupByTpn.empty(),
                    "Controller dispose left canonical TPG ownership behind: groups="
                        << m_rtpTpGroups.size()
                        << ", member-index=" << m_rtpTpGroupByTpn.size());

    if (m_ctpTransportService != nullptr)
    {
        m_ctpTransportService->Dispose();
    }
    m_ctpTransportService = nullptr;
    if (m_function != nullptr)
    {
        m_function->Dispose();
    }
    if (m_transaction != nullptr)
    {
        m_transaction->Dispose();
    }
    m_transaction = nullptr;
    m_function = nullptr;
    m_ldstEndpoint = nullptr;
    m_transportChannelManager = nullptr;
    m_portsByDestination.clear();
    m_ctpEntityPorts.clear();
    m_tpConnectionManager = nullptr;
    Object::DoDispose();
}

Ptr<UbTransportChannelManager>
UbController::GetTransportChannelManager() const
{
    return m_transportChannelManager;
}

Ptr<UbTransportGroup>
UbController::CreateRtpTpGroup(const std::vector<Ptr<UbTransportChannel>>& members,
                               uint32_t initialSelectionCursor)
{
    NS_ABORT_MSG_IF(members.empty(), "Cannot create an empty RTP TPG");
    NS_ABORT_MSG_IF(m_nextRtpTpGroupId == std::numeric_limits<uint64_t>::max(),
                    "RTP TPG identity exhausted");

    std::vector<UbTransportGroupMember> records;
    records.reserve(members.size());
    std::set<uint32_t> seenTpns;
    uint64_t existingGroupId = 0;
    for (const Ptr<UbTransportChannel>& member : members)
    {
        NS_ABORT_MSG_IF(member == nullptr, "Cannot add a null TP to an RTP TPG");
        NS_ABORT_MSG_IF(!seenTpns.insert(member->GetTpn()).second,
                        "Cannot add the same TP to an RTP TPG twice");
        records.push_back({member->GetTpn(), member->GetLifecycleOwner()});
        const auto existing = m_rtpTpGroupByTpn.find(member->GetTpn());
        if (existing != m_rtpTpGroupByTpn.end())
        {
            NS_ABORT_MSG_IF(existingGroupId != 0 && existingGroupId != existing->second,
                            "RTP TPG members already belong to different groups");
            existingGroupId = existing->second;
        }
    }

    if (existingGroupId != 0)
    {
        const auto existing = m_rtpTpGroups.find(existingGroupId);
        NS_ABORT_MSG_IF(existing == m_rtpTpGroups.end() || existing->second == nullptr,
                        "RTP TPG member index references a missing group");
        Ptr<UbTransportGroup> group = existing->second;
        if (!group->IsAcceptingNewOperations())
        {
            return nullptr;
        }
        NS_ABORT_MSG_IF(group->GetMemberCount() != records.size(),
                        "A TP can belong to only one RTP TPG");
        for (uint32_t index = 0; index < records.size(); ++index)
        {
            NS_ABORT_MSG_IF(group->GetMember(index).tpn != records[index].tpn ||
                                group->GetMember(index).tpIdentity != records[index].tpIdentity,
                            "Existing RTP TPG membership does not match the requested group");
        }
        return group;
    }

    const uint64_t localId = ++m_nextRtpTpGroupId;
    Ptr<UbLifecycleCoordinator> coordinator =
        UbLifecycleCoordinator::GetOrCreate(GetObject<Node>());
    const UbLifecycleResourceIdentity identity =
        coordinator->OpenResource(UbLifecycleResourceKind::RTP_TPG, localId);
    Ptr<UbTransportGroup> group = CreateObject<UbTransportGroup>();
    group->Init(identity, records, initialSelectionCursor);
    const bool inserted = m_rtpTpGroups.emplace(localId, group).second;
    NS_ABORT_MSG_IF(!inserted, "Duplicate RTP TPG collection identity");
    for (const UbTransportGroupMember& member : records)
    {
        const bool indexed = m_rtpTpGroupByTpn.emplace(member.tpn, localId).second;
        NS_ABORT_MSG_IF(!indexed, "A TP can belong to only one RTP TPG");
    }
    return group;
}

Ptr<UbTransportGroup>
UbController::ResolveRtpTpGroup(const UbLifecycleResourceIdentity& identity) const
{
    Ptr<Node> node = GetObject<Node>();
    Ptr<UbLifecycleCoordinator> coordinator =
        node == nullptr ? nullptr : node->GetObject<UbLifecycleCoordinator>();
    if (identity.kind != UbLifecycleResourceKind::RTP_TPG || node == nullptr ||
        identity.ownerNodeId != node->GetId() || coordinator == nullptr ||
        !coordinator->IsResourceActive(identity))
    {
        return nullptr;
    }
    const auto group = m_rtpTpGroups.find(identity.localId);
    if (group == m_rtpTpGroups.end() || group->second == nullptr ||
        group->second->GetLifecycleIdentity() != identity)
    {
        return nullptr;
    }
    return group->second;
}

Ptr<UbTransportGroup>
UbController::ResolveRtpTpGroupForMember(
    const UbLifecycleResourceIdentity& tpIdentity) const
{
    if (tpIdentity.kind != UbLifecycleResourceKind::RTP_ENDPOINT)
    {
        return nullptr;
    }
    const auto membership = m_rtpTpGroupByTpn.find(static_cast<uint32_t>(tpIdentity.localId));
    if (membership == m_rtpTpGroupByTpn.end())
    {
        return nullptr;
    }
    const auto group = m_rtpTpGroups.find(membership->second);
    if (group == m_rtpTpGroups.end() || group->second == nullptr)
    {
        return nullptr;
    }
    for (uint32_t index = 0; index < group->second->GetMemberCount(); ++index)
    {
        if (group->second->GetMember(index).tpIdentity == tpIdentity)
        {
            return group->second;
        }
    }
    return nullptr;
}

void
UbController::FinalizeRtpTpGroupMemberRemoval(Ptr<UbTransportGroup> group, uint32_t index)
{
    NS_ABORT_MSG_IF(group == nullptr || index >= group->GetMemberCount(),
                    "TPG member finalize requires an exact member");
    group->MarkMemberRetiring(index);
    const UbTransportGroupMember removed = group->RemoveMember(index);
    const auto membership = m_rtpTpGroupByTpn.find(removed.tpn);
    NS_ABORT_MSG_IF(membership == m_rtpTpGroupByTpn.end() ||
                        membership->second != group->GetLifecycleIdentity().localId,
                    "TPG member reverse index is stale");
    m_rtpTpGroupByTpn.erase(membership);
    if (m_transportChannelManager != nullptr)
    {
        m_transportChannelManager->NotifyStateChanged(removed.tpn);
    }
}

UbTpgMemberMutationStatus
UbController::AddRtpTpGroupMember(
    const UbLifecycleResourceIdentity& groupIdentity,
    const UbLifecycleResourceIdentity& tpIdentity)
{
    Ptr<UbTransportGroup> group = ResolveRtpTpGroup(groupIdentity);
    if (group == nullptr)
    {
        return UbTpgMemberMutationStatus::NOT_FOUND;
    }
    if (group->IsDestroyPending() ||
        (!group->IsAcceptingNewOperations() && !group->HasPendingLastMemberRemoval()))
    {
        return UbTpgMemberMutationStatus::REJECTED;
    }

    Ptr<Node> node = GetObject<Node>();
    Ptr<UbLifecycleCoordinator> coordinator =
        UbLifecycleCoordinator::GetOrCreate(node);
    if (tpIdentity.kind != UbLifecycleResourceKind::RTP_ENDPOINT ||
        tpIdentity.ownerNodeId != node->GetId() ||
        tpIdentity.localId > std::numeric_limits<uint32_t>::max() ||
        !coordinator->IsResourceActive(tpIdentity))
    {
        return UbTpgMemberMutationStatus::REJECTED;
    }
    const uint32_t tpn = static_cast<uint32_t>(tpIdentity.localId);
    Ptr<UbTransportChannel> transport = m_transportChannelManager->ResolveLiveTp(tpn, tpIdentity);
    if (transport == nullptr || group->FindMemberIndex(tpIdentity) >= 0 ||
        m_rtpTpGroupByTpn.find(tpn) != m_rtpTpGroupByTpn.end())
    {
        return UbTpgMemberMutationStatus::REJECTED;
    }

    UbTransportGroupMember member{tpn, tpIdentity};
    bool memberInserted = false;
    try
    {
        group->AddMember(member);
        memberInserted = true;
        const bool indexed = m_rtpTpGroupByTpn.emplace(tpn, groupIdentity.localId).second;
        if (!indexed)
        {
            const int32_t index = group->FindMemberIndex(tpIdentity);
            NS_ABORT_MSG_IF(index < 0, "TPG AddMember rollback lost the inserted member");
            group->RemoveMember(static_cast<uint32_t>(index));
            return UbTpgMemberMutationStatus::REJECTED;
        }
    }
    catch (...)
    {
        if (memberInserted)
        {
            const int32_t index = group->FindMemberIndex(tpIdentity);
            if (index >= 0)
            {
                group->RemoveMember(static_cast<uint32_t>(index));
            }
        }
        throw;
    }

    if (group->HasPendingLastMemberRemoval())
    {
        const int32_t oldIndex =
            group->FindMemberIndex(group->GetPendingLastMemberRemoval());
        NS_ABORT_MSG_IF(oldIndex < 0,
                        "Pending last TPG member disappeared before replacement");
        FinalizeRtpTpGroupMemberRemoval(group, static_cast<uint32_t>(oldIndex));
        group->ClearPendingLastMemberRemoval();
        group->ResumeNewOperations();
    }
    if (m_transaction != nullptr)
    {
        m_transaction->NotifyRtpTpGroupMemberAvailable(groupIdentity);
    }
    return UbTpgMemberMutationStatus::ADDED;
}

UbTpgMemberMutationStatus
UbController::RemoveRtpTpGroupMember(
    const UbLifecycleResourceIdentity& groupIdentity,
    const UbLifecycleResourceIdentity& tpIdentity,
    UbDestroyReason reason)
{
    Ptr<UbTransportGroup> group = ResolveRtpTpGroup(groupIdentity);
    if (group == nullptr)
    {
        return UbTpgMemberMutationStatus::NOT_FOUND;
    }
    const int32_t memberIndex = group->FindMemberIndex(tpIdentity);
    if (memberIndex < 0)
    {
        return UbTpgMemberMutationStatus::NOT_FOUND;
    }
    if (group->HasPendingLastMemberRemoval())
    {
        return group->GetPendingLastMemberRemoval() == tpIdentity
                   ? UbTpgMemberMutationStatus::PENDING
                   : UbTpgMemberMutationStatus::REJECTED;
    }

    if (group->GetMemberCount() > 1)
    {
        FinalizeRtpTpGroupMemberRemoval(group, static_cast<uint32_t>(memberIndex));
        return UbTpgMemberMutationStatus::REMOVED;
    }

    if (m_transaction != nullptr && m_transaction->HasRtpTpGroupWork(groupIdentity))
    {
        if (reason == UbDestroyReason::ERROR ||
            reason == UbDestroyReason::SIMULATION_STOP)
        {
            group->FreezeNewOperations();
            if (m_transaction != nullptr)
            {
                const bool discardRetainedSegments = reason == UbDestroyReason::SIMULATION_STOP;
                m_transaction->TerminateRtpTpGroupOperations(
                    groupIdentity,
                    discardRetainedSegments ? UbWorkOutcome::FLUSHED : UbWorkOutcome::FAILED,
                    discardRetainedSegments);
            }
            const auto canonical = m_rtpTpGroups.find(groupIdentity.localId);
            if (canonical == m_rtpTpGroups.end() || canonical->second != group ||
                ResolveRtpTpGroup(groupIdentity) != group)
            {
                return UbTpgMemberMutationStatus::NOT_FOUND;
            }
            NS_ABORT_MSG_IF(m_transaction != nullptr &&
                                m_transaction->HasRtpTpGroupWork(groupIdentity),
                            "Typed last TPG member cleanup did not drain exact group work");
            const int32_t currentIndex = group->FindMemberIndex(tpIdentity);
            if (currentIndex < 0)
            {
                return UbTpgMemberMutationStatus::NOT_FOUND;
            }
            FinalizeRtpTpGroupMemberRemoval(group, static_cast<uint32_t>(currentIndex));
            group->ResumeNewOperations();
            return UbTpgMemberMutationStatus::REMOVED;
        }
        group->FreezeNewOperations();
        group->SetPendingLastMemberRemoval(tpIdentity);
        return UbTpgMemberMutationStatus::PENDING;
    }

    FinalizeRtpTpGroupMemberRemoval(group, static_cast<uint32_t>(memberIndex));
    return UbTpgMemberMutationStatus::REMOVED;
}

void
UbController::FinalizeRtpTpGroupDestroy(Ptr<UbTransportGroup> group)
{
    NS_ABORT_MSG_IF(group == nullptr, "TPG destroy finalize requires an exact group");
    const UbLifecycleResourceIdentity identity = group->GetLifecycleIdentity();
    Ptr<UbLifecycleCoordinator> coordinator =
        UbLifecycleCoordinator::GetOrCreate(GetObject<Node>());
    NS_ABORT_MSG_IF(m_transaction != nullptr && m_transaction->HasRtpTpGroupWork(identity),
                    "TPG destroy finalize requires drained group work");
    if (m_transaction != nullptr)
    {
        m_transaction->RetireRtpTxQueue(identity);
        m_transaction->EraseRtpTpGroupBindings(identity);
    }
    while (group->GetMemberCount() != 0)
    {
        FinalizeRtpTpGroupMemberRemoval(group, group->GetMemberCount() - 1);
    }
    if (!coordinator->GetSnapshot(identity).retired)
    {
        coordinator->RecordSuccessfulTerminal(identity);
        coordinator->RetireResource(identity);
    }
    const auto record = m_rtpTpGroups.find(identity.localId);
    NS_ABORT_MSG_IF(record == m_rtpTpGroups.end() || record->second != group,
                    "TPG destroy finalize requires the canonical collection record");
    m_rtpTpGroups.erase(record);
}

UbDestroyStatus
UbController::DestroyRtpTpGroup(const UbLifecycleResourceIdentity& groupIdentity,
                                UbDestroyReason reason)
{
    Ptr<UbTransportGroup> group = ResolveRtpTpGroup(groupIdentity);
    if (group == nullptr && m_disposing && reason == UbDestroyReason::SIMULATION_STOP)
    {
        const auto canonical = m_rtpTpGroups.find(groupIdentity.localId);
        if (canonical != m_rtpTpGroups.end() && canonical->second != nullptr &&
            canonical->second->GetLifecycleIdentity() == groupIdentity)
        {
            group = canonical->second;
        }
    }
    if (group == nullptr)
    {
        return UbDestroyStatus::NOT_FOUND;
    }
    const UbTpgCleanupMode requestedMode =
        reason == UbDestroyReason::SIMULATION_STOP
            ? UbTpgCleanupMode::FORCE
            : (reason == UbDestroyReason::ERROR ? UbTpgCleanupMode::ABORT
                                                : UbTpgCleanupMode::GRACEFUL);
    group->RequestDestroy(requestedMode);
    group->FreezeNewOperations();
    if (group->GetCleanupMode() != UbTpgCleanupMode::GRACEFUL && m_transaction != nullptr)
    {
        const bool discardRetainedSegments = group->GetCleanupMode() == UbTpgCleanupMode::FORCE;
        m_transaction->TerminateRtpTpGroupOperations(
            groupIdentity,
            discardRetainedSegments ? UbWorkOutcome::FLUSHED : UbWorkOutcome::FAILED,
            discardRetainedSegments);
        const auto canonical = m_rtpTpGroups.find(groupIdentity.localId);
        if (canonical == m_rtpTpGroups.end() || canonical->second != group)
        {
            return UbDestroyStatus::COMPLETED;
        }
    }
    if (m_transaction != nullptr && m_transaction->HasRtpTpGroupWork(groupIdentity))
    {
        return UbDestroyStatus::PENDING;
    }

    FinalizeRtpTpGroupDestroy(group);
    return UbDestroyStatus::COMPLETED;
}

void
UbController::NotifyRtpTpGroupWorkChanged(
    const UbLifecycleResourceIdentity& groupIdentity)
{
    Ptr<UbTransportGroup> group = ResolveRtpTpGroup(groupIdentity);
    if (group == nullptr ||
        (!group->IsDestroyPending() && !group->HasPendingLastMemberRemoval()))
    {
        return;
    }
    if (m_transaction != nullptr && m_transaction->HasRtpTpGroupWork(groupIdentity))
    {
        return;
    }
    if (group->IsDestroyPending())
    {
        FinalizeRtpTpGroupDestroy(group);
        return;
    }
    const int32_t index = group->FindMemberIndex(group->GetPendingLastMemberRemoval());
    NS_ABORT_MSG_IF(index < 0, "Pending last TPG member disappeared before use-lease drain");
    FinalizeRtpTpGroupMemberRemoval(group, static_cast<uint32_t>(index));
    group->ClearPendingLastMemberRemoval();
    group->ResumeNewOperations();
}

// Port management
void UbController::AddPortDestination(Ptr<UbPort> port, uint32_t destination)
{
    NS_LOG_FUNCTION(this << port << destination);
    if (!port) {
        NS_LOG_WARN("Trying to add null port");
        return;
    }

    m_portsByDestination[destination].push_back(port);
    NS_LOG_DEBUG("Added port to destination " << destination);
}

void UbController::RemovePortDestination(Ptr<UbPort> port, uint32_t destination)
{
    NS_LOG_FUNCTION(this << port << destination);
    if (!port) {
        NS_LOG_WARN("Trying to remove null port");
        return;
    }

    auto it = m_portsByDestination.find(destination);
    if (it != m_portsByDestination.end())
    {
        std::vector<Ptr<UbPort>>& ports = it->second;
        ports.erase(std::remove(ports.begin(), ports.end(), port), ports.end());

        if (ports.empty()) {
            m_portsByDestination.erase(it);
        }
        NS_LOG_DEBUG("Removed port from destination " << destination);
    }
}

std::vector<Ptr<UbPort>> UbController::GetAvailablePorts(uint32_t destination) const
{
    NS_LOG_FUNCTION(this << destination);

    auto it = m_portsByDestination.find(destination);
    if (it != m_portsByDestination.end())
    {
        return it->second;
    }

    return {};
}

Ptr<UbFunction> UbController::GetUbFunction()
{
    return m_function;
}

Ptr<UbTransaction> UbController::GetUbTransaction()
{
    return m_transaction;
}

bool
UbController::SubmitUrmaWqe(uint32_t jettyNum,
                            Ptr<UbWqe> wqe,
                            Callback<void, uint32_t, uint32_t> completionObserver)
{
    if (wqe == nullptr || m_function == nullptr || m_transaction == nullptr)
    {
        return false;
    }
    Ptr<UbJetty> jetty = m_function->GetJetty(jettyNum);
    if (jetty == nullptr)
    {
        return false;
    }

    const bool hasRtpBinding = m_transaction->HasJettyTpBinding(jettyNum);
    const bool hasCtpPreparation =
        m_ctpTransportService != nullptr && m_ctpTransportService->HasJettyPreparation(jettyNum);
    if (hasRtpBinding == hasCtpPreparation)
    {
        return false;
    }
    bool accepted = false;
    if (hasRtpBinding)
    {
        accepted = m_function->SubmitWqe(wqe, jettyNum).status ==
                   UbWqeSubmissionStatus::ACCEPTED;
    }
    else
    {
        accepted = m_ctpTransportService->SubmitPreparedWqe(jettyNum, wqe);
    }
    if (!accepted)
    {
        return false;
    }
    if (!completionObserver.IsNull())
    {
        jetty->SetCompletionObserver(completionObserver);
    }
    return true;
}

Ptr<UbLdstEndpoint> UbController::GetLdstEndpoint()
{
    return m_ldstEndpoint;
}

void
UbController::CreateCtpEntity(uint32_t entityId, const std::vector<uint32_t>& memberPorts)
{
    std::vector<uint16_t> ports = ValidateCtpEntityDefinition(entityId, memberPorts);
    m_ctpEntityPorts.emplace(entityId, std::move(ports));
}

std::vector<uint16_t>
UbController::ValidateCtpEntityDefinition(uint32_t entityId,
                                          const std::vector<uint32_t>& memberPorts) const
{
    NS_ABORT_MSG_IF(m_ctpEntitiesFrozen, "Cannot create a CTP Entity after the registry is frozen");
    NS_ABORT_MSG_IF(entityId == 0 || entityId > UB_COMPACT_EID_MAX,
                    "CTP Entity ID must be in the non-zero compact EID range: " << entityId);
    NS_ABORT_MSG_IF(memberPorts.empty(), "Cannot create an empty CTP Entity " << entityId);
    NS_ABORT_MSG_IF(m_ctpEntityPorts.contains(entityId), "Duplicate CTP Entity ID " << entityId);
    Ptr<Node> node = GetObject<Node>();
    NS_ABORT_MSG_IF(node == nullptr, "CTP Entity registry requires an owning node");
    Ptr<UbSwitch> sw = node->GetObject<UbSwitch>();
    NS_ABORT_MSG_IF(sw == nullptr || sw->GetNodeType() != UB_DEVICE,
                    "CTP Entity registry can only be installed on a UB_DEVICE host");
    std::vector<uint16_t> ports;
    ports.reserve(memberPorts.size());
    for (uint32_t portId : memberPorts)
    {
        NS_ABORT_MSG_IF(portId > CTP_MAX_CNA16_PORT_ID,
                        "CTP Entity " << entityId << " port " << portId
                                      << " cannot be encoded as CNA16");
        Ptr<UbPort> port = nullptr;
        for (uint32_t deviceIndex = 0; deviceIndex < node->GetNDevices(); ++deviceIndex)
        {
            Ptr<UbPort> candidate = DynamicCast<UbPort>(node->GetDevice(deviceIndex));
            if (candidate != nullptr && candidate->GetIfIndex() == portId)
            {
                port = candidate;
                break;
            }
        }
        NS_ABORT_MSG_IF(port == nullptr,
                        "CTP Entity " << entityId << " port " << portId
                                      << " is not a UB port on node " << node->GetId());
        ports.push_back(static_cast<uint16_t>(portId));
    }
    std::sort(ports.begin(), ports.end());
    ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
    NS_ABORT_MSG_IF(ports.empty(), "CTP Entity " << entityId << " has no unique ports");
    return ports;
}

bool
UbController::HasCtpEntity(uint32_t entityId) const
{
    return m_ctpEntityPorts.contains(entityId);
}

bool
UbController::IsCtpEntityPortMember(uint32_t entityId, uint32_t portId) const
{
    const auto entity = m_ctpEntityPorts.find(entityId);
    return entity != m_ctpEntityPorts.end() &&
           std::binary_search(entity->second.begin(), entity->second.end(), portId);
}

const std::vector<uint16_t>&
UbController::GetCtpEntityPorts(uint32_t entityId) const
{
    const auto entity = m_ctpEntityPorts.find(entityId);
    NS_ABORT_MSG_IF(entity == m_ctpEntityPorts.end(), "Unknown CTP Entity ID " << entityId);
    return entity->second;
}

uint16_t
UbController::SelectCtpEntityMemberPort(uint32_t entityId, uint8_t loadBalanceField) const
{
    NS_ABORT_MSG_IF(!m_ctpEntitiesFrozen,
                    "Cannot select a CTP Entity member before the registry is frozen");
    const std::vector<uint16_t>& ports = GetCtpEntityPorts(entityId);
    return ports[loadBalanceField % ports.size()];
}

std::vector<uint32_t>
UbController::CollectDefaultCtpEntityPorts() const
{
    Ptr<Node> node = GetObject<Node>();
    NS_ABORT_MSG_IF(node == nullptr, "Default CTP Entity requires a host node");
    Ptr<UbSwitch> sw = node->GetObject<UbSwitch>();
    NS_ABORT_MSG_IF(sw == nullptr || sw->GetNodeType() != UB_DEVICE,
                    "Default CTP Entity requires a UB_DEVICE host");

    std::vector<uint32_t> memberPorts;
    for (uint32_t deviceIndex = 0; deviceIndex < node->GetNDevices(); ++deviceIndex)
    {
        Ptr<UbPort> port = DynamicCast<UbPort>(node->GetDevice(deviceIndex));
        if (port != nullptr)
        {
            memberPorts.push_back(port->GetIfIndex());
        }
    }
    return memberPorts;
}

void
UbController::CreateDefaultCtpEntity(uint32_t entityId)
{
    NS_ABORT_MSG_IF(HasCtpEntity(entityId), "Default CTP Entity " << entityId << " already exists");
    CreateCtpEntity(entityId, CollectDefaultCtpEntityPorts());
}

void
UbController::FreezeCtpEntities()
{
    m_ctpEntitiesFrozen = true;
}

bool
UbController::AreCtpEntitiesFrozen() const
{
    return m_ctpEntitiesFrozen;
}

Ptr<UbCtpTransportService> UbController::GetCtpTransportService()
{
    if (m_ctpTransportService == nullptr)
    {
        m_ctpTransportService = CreateObject<UbCtpTransportService>();
        m_ctpTransportService->SetNode(GetObject<Node>());
        if (!m_ctpFirstPacketSendsCallback.IsNull())
        {
            m_ctpTransportService->TraceConnectWithoutContext("FirstPacketSendsNotify",
                                                              m_ctpFirstPacketSendsCallback);
        }
        if (!m_ctpLastPacketAcksCallback.IsNull())
        {
            m_ctpTransportService->TraceConnectWithoutContext("LastPacketACKsNotify",
                                                              m_ctpLastPacketAcksCallback);
        }
    }
    return m_ctpTransportService;
}

Ptr<UbCtpTransportService> UbController::PeekCtpTransportService() const
{
    return m_ctpTransportService;
}

void
UbController::SetCtpPacketTimingTraceCallbacks(CtpPacketTimingCallback firstPacketSendsCallback,
                                               CtpPacketTimingCallback lastPacketAcksCallback)
{
    m_ctpFirstPacketSendsCallback = firstPacketSendsCallback;
    m_ctpLastPacketAcksCallback = lastPacketAcksCallback;
    if (m_ctpTransportService != nullptr && !m_ctpFirstPacketSendsCallback.IsNull())
    {
        m_ctpTransportService->TraceConnectWithoutContext("FirstPacketSendsNotify",
                                                          m_ctpFirstPacketSendsCallback);
    }
    if (m_ctpTransportService != nullptr && !m_ctpLastPacketAcksCallback.IsNull())
    {
        m_ctpTransportService->TraceConnectWithoutContext("LastPacketACKsNotify",
                                                          m_ctpLastPacketAcksCallback);
    }
}

// ============================ KV-push (responder side) ============================

Ptr<UbPort>
UbController::FirstKvUbPort() const
{
    Ptr<Node> node = GetObject<Node>();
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

void
UbController::HandleKvFrame(Ptr<Packet> frame, uint32_t sourceNodeId, uint32_t inPort)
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
        // Every request the 1825 doorbelled reserves receive buffer there until exactly its
        // length has crossed the 1825, so a request is never dropped here: one that arrives
        // while a read of the task is in progress runs after it.
        if (KvAsuQueueEnabled())
        {
            // The 1825 queues requests; here they wait for the 1825's credit and are read from
            // the SSD only as that credit arrives.
            // A request header names a batch of IOs; every IO of the batch hangs on the chain
            // and takes credit on its own.
            const uint32_t ioCount =
                m_kvBatchLeft.count(taskId) == 0 ? std::max<uint32_t>(1, static_cast<uint32_t>(kv.GetKvAddr() >> 48)) : 0;
            const uint64_t ioBytes = ioCount ? (kv.GetLength() + ioCount - 1) / ioCount : 0;
            for (uint32_t io = 0; io < ioCount; ++io)
            {
                const uint64_t left = kv.GetLength() - io * ioBytes;
                KvReq req;
                req.taskId = taskId;
                req.client = sourceNodeId;
                req.port = inPort;
                req.vl = kv.GetVl();
                req.length = std::min(ioBytes, left);
                req.offset = kv.GetOffset() + static_cast<uint32_t>(io * ioBytes);
                req.qpn = kv.GetQpn();
                req.ioIndex = io;
                req.ioCount = ioCount;
                KvEnqueue(req);
            }
            if (ioCount)
            {
                m_kvBatchLeft[taskId] = ioCount;
            }
            break;
        }
        const auto running = m_kvPushTasks.find(taskId);
        if (running != m_kvPushTasks.end())
        {
            running->second.rereads.emplace(kv.GetOffset(), kv.GetLength(), inPort);
            break;
        }
        KvPushTask push;
        push.taskId = taskId;
        push.dstNode = sourceNodeId;
        push.vl = kv.GetVl();
        push.remaining = kv.GetLength();
        push.offset = kv.GetOffset();
        push.ubPort = inPort;
        push.qpn = kv.GetQpn();
        push.wqeLength = kv.GetLength();
        push.seq = ++m_kvIoSeq;
        m_kvPushTasks[KvTaskKey(taskId, 0)] = push;
        SubmitKvRead(KvTaskKey(taskId, 0));
        break;
    }
    case KvOpcode::KV_CQE:
        break; // completions now travel from the 1815e to the requester
    case KvOpcode::KV_UB_CNP:
        // UB_KV_CTP_CC: the 1825 saw a union mark on this 1815e's KV data on that VL; the CTP
        // sender rate control of every requester this 1815e pushes to on that VL reacts as to a
        // CTP CNP.
        if (KvCtpCcEnabled())
        {
            if (std::getenv("KVDBG_CTPCC"))
            {
                utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), sourceNodeId,
                                               kv.GetVl(), "UBCNPRX", 0);
            }
            if (Ptr<UbCtpTransportService> service = GetCtpTransportService())
            {
                service->OnKvCnpReceived(sourceNodeId, kv.GetVl(), 1);
            }
        }
        break;
    case KvOpcode::KV_CREDIT:
        // The 1825's completion of a 4KB RDMA message: resizes the QP's credit when it carries one.
        if (KvAsuQueueEnabled() && kv.GetKvAddr() != 0)
        {
            OnKvCredit(kv.GetTaskId(), kv.GetQpn(), kv.GetLength());
        }
        else if (KvAsuQueueEnabled() && m_kvNodeCredit)
        {
            // No credit in it: the 1825 only reports congestion on the requester's QP.
            OnKvCongestion(kv.GetTaskId());
        }
        break;
    case KvOpcode::KV_ACK:
        // The 1825 forwarded a push frame as an RDMA write and the requester's NIC acknowledged
        // it: the credit of those bytes is free again.
        OnKvAck(kv.GetTaskId(), kv.GetOffset(), kv.GetLength(), kv.GetKvAddr());
        break;
    default:
        break;
    }
}

bool
UbController::KvCtpCcEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_CTP_CC", on) && on.Get();
    }();
    return enabled;
}

bool
UbController::KvCcEnabled()
{
    static const bool enabled = []() {
        BooleanValue cc;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_CC", cc) && cc.Get();
    }();
    return enabled;
}

uint64_t
UbController::KvQpKey(uint32_t requester, uint32_t qpn)
{
    return (static_cast<uint64_t>(requester) << 32) | qpn;
}

bool
UbController::KvAsuQueueEnabled()
{
    static const bool enabled = []() {
        BooleanValue q;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_ASU_QUEUE", q) && q.Get();
    }();
    return enabled;
}

int64_t&
UbController::KvBigFree()
{
    if (m_kvBigTotal < 0)
    {
        m_kvBigTotal = static_cast<int64_t>(m_kvBigCreditBytes);
        m_kvBigFree = m_kvBigTotal;
    }
    return m_kvBigFree;
}

uint64_t
UbController::KvChainKey(uint32_t requester, uint32_t qpn)
{
    // Scheme 1 chains IOs per QP; otherwise every IO of a requester node shares one chain.
    return m_kvChainGranularity == KV_CHAIN_QP ? KvQpKey(requester, qpn) : requester;
}

int64_t&
UbController::KvChainFree(uint64_t key)
{
    KvChain& chain = m_kvChains[key];
    if (chain.total < 0)
    {
        // With the node credit the requester's chain starts at its own size, not KvChainCreditBytes.
        chain.total = static_cast<int64_t>(m_kvNodeCredit && m_kvChainGranularity == KV_CHAIN_NODE
                                               ? KvNodeCreditTotal(static_cast<uint32_t>(key))
                                               : m_kvChainCreditBytes);
        chain.free = chain.total;
    }
    return chain.free;
}

int64_t&
UbController::KvNodeFree(uint32_t requester)
{
    // Per-QP chains share one pool of the node's credit; with one chain per node that chain is the pool.
    if (m_kvChainGranularity == KV_CHAIN_QP)
    {
        auto it = m_kvNodeFree.find(requester);
        if (it == m_kvNodeFree.end())
        {
            const int64_t start = static_cast<int64_t>(m_kvNodeCredit
                                                           ? KvNodeCreditTotal(requester)
                                                           : m_kvChainCreditBytes);
            it = m_kvNodeFree.emplace(requester, start).first;
            m_kvNodeTotal[requester] = start;
        }
        return it->second;
    }
    return KvChainFree(requester);
}

void
UbController::KvEnqueue(const KvReq& req)
{
    const uint64_t key = KvChainKey(req.client, req.qpn);
    int64_t& node = KvChainFree(key);
    const uint64_t needed = KvStartCredit(req);
    // Whole-IO charging: a chain's credit never stays below one WQE of an IO waiting on it.
    // Per-unit charging: one unit is enough to start, the IO's credit may be any size.
    if (!KvPerUnit() && m_kvChains[key].total < static_cast<int64_t>(needed))
    {
        node += static_cast<int64_t>(needed) - m_kvChains[key].total;
        m_kvChains[key].total = static_cast<int64_t>(needed);
    }
    // Per-unit charging: a big IO takes the global credit per unit too, not at its start.
    const bool bigAtStart = !KvPerUnit() && req.length >= m_kvBigIoThresholdBytes;
    int64_t* big = bigAtStart ? &KvBigFree() : nullptr;
    int64_t* pool = m_kvChainGranularity == KV_CHAIN_QP ? &KvNodeFree(req.client) : nullptr;
    // Enough credit: charge it and read at once. A small IO needs its chain's credit (and its
    // node's, with per-QP chains), a big IO those and the global credit.
    if (node >= static_cast<int64_t>(needed) &&
        (pool == nullptr || *pool >= static_cast<int64_t>(needed)) &&
        (big == nullptr || *big >= static_cast<int64_t>(needed)))
    {
        // Per-unit charging only tests that one unit is free here: every unit is charged when
        // it leaves (KvChargeUnit) and given back when the 1825 acknowledges it.
        if (!KvPerUnit())
        {
            node -= static_cast<int64_t>(needed);
            if (pool != nullptr)
            {
                *pool -= static_cast<int64_t>(needed);
            }
            if (big != nullptr)
            {
                *big -= static_cast<int64_t>(needed);
            }
        }
        KvStartRead(req);
        return;
    }
    // Otherwise it waits on its chain, uncharged.
    KvChain& chain = m_kvChains[key];
    if (m_kvChainGranularity == KV_CHAIN_QP && chain.chain.empty())
    {
        m_kvWaiting.push_back(key);
    }
    chain.chain.push_back(req);
    KvScheduleCheck();
}

void
UbController::KvStartRead(const KvReq& req)
{
    KvPushTask push;
    push.taskId = req.taskId;
    push.dstNode = req.client;
    push.vl = req.vl;
    push.remaining = req.length;
    push.offset = req.offset;
    push.ubPort = req.port;
    push.qpn = req.qpn;
    push.wqeLength = req.length;
    push.ioIndex = req.ioIndex;
    push.ioCount = req.ioCount;
    push.seq = ++m_kvIoSeq;
    m_kvPushTasks[KvTaskKey(req.taskId, req.ioIndex)] = push;
    // The IO holds its credit until the 1825 acknowledges its data frame by frame.
    KvAckRecord record;
    record.client = req.client;
    record.qpn = req.qpn;
    record.offset = req.offset;
    record.length = req.length;
    record.big = KvIsBig(req.client, req.length);
    record.pushKey = KvTaskKey(req.taskId, req.ioIndex);
    const uint64_t ackId = ++m_kvAckNextId;
    m_kvAckRecords.emplace(ackId, std::move(record));
    m_kvAckByTask.emplace(req.taskId, ackId);
    ApplyEgressIoBurst();
    SubmitKvRead(KvTaskKey(req.taskId, req.ioIndex));
}

uint64_t
UbController::KvTaskKey(uint32_t taskId, uint32_t ioIndex)
{
    return (static_cast<uint64_t>(taskId) << 8) | ioIndex;
}

void
UbController::ApplyEgressIoBurst()
{
    if (m_kvEgressIoBurstApplied || m_kvEgressIoBurstBytes == 0)
    {
        return;
    }
    m_kvEgressIoBurstApplied = true;
    Ptr<UbSwitch> sw = GetObject<UbSwitch>();
    Ptr<UbDwrrAllocator> allocator = sw != nullptr ? DynamicCast<UbDwrrAllocator>(sw->GetAllocator())
                                                   : nullptr;
    if (allocator == nullptr)
    {
        return; // strict priority already serves a VL until its queue is empty
    }
    const uint32_t vlNum = sw->GetVLNum();
    for (uint32_t vl = 0; vl < vlNum; ++vl)
    {
        allocator->SetQuantum(vl, static_cast<uint32_t>(m_kvEgressIoBurstBytes));
    }
}

void
UbController::KvDequeue()
{
    bool progress = true;
    while (progress)
    {
        progress = false;
        // Big IOs on the global chain hold their node credit already: one starts as soon as the
        // global credit covers it.
        while (!m_kvBigQ.empty() && KvBigFree() >= static_cast<int64_t>(m_kvBigQ.front().length))
        {
            const KvReq head = m_kvBigQ.front();
            m_kvBigQ.pop_front();
            KvBigFree() -= static_cast<int64_t>(head.length);
            KvStartRead(head);
            progress = true;
        }
        // Node chains, first in, first out. A small IO needs its chain's credit (and its node's,
        // with per-QP chains). A big IO needs those and the global credit: with the node's credit
        // but not the global one it takes the node's credit and moves on to the global chain;
        // without the node's credit it stays and holds the chain.
        if (m_kvChainGranularity == KV_CHAIN_QP)
        {
            // Per-QP chains share the node's credit. Each chain with queued IOs is tried once a
            // pass and starts at most one IO, then goes to the back: no chain spends what the
            // others wait for, and a chain short of its own credit holds none of the others up.
            for (size_t tries = m_kvWaiting.size(); tries > 0 && !m_kvWaiting.empty(); --tries)
            {
                const uint64_t key = m_kvWaiting.front();
                m_kvWaiting.pop_front();
                KvChain& chain = m_kvChains[key];
                const KvReq head = chain.chain.front();
                const uint64_t needed = KvStartCredit(head);
                const bool big = !KvPerUnit() && head.length >= m_kvBigIoThresholdBytes;
                // Whole-IO charging: a resize never strands an IO, the chain's credit covers at
                // least one of its WQEs. Per-unit charging needs one unit, so nothing to raise.
                if (!KvPerUnit() && chain.total < static_cast<int64_t>(needed))
                {
                    chain.free += static_cast<int64_t>(needed) - chain.total;
                    chain.total = static_cast<int64_t>(needed);
                }
                int64_t& pool = KvNodeFree(head.client);
                if (chain.free < static_cast<int64_t>(needed) || pool < static_cast<int64_t>(needed))
                {
                    m_kvWaiting.push_back(key);
                    continue;
                }
                chain.chain.pop_front();
                if (!KvPerUnit())
                {
                    chain.free -= static_cast<int64_t>(needed);
                    pool -= static_cast<int64_t>(needed);
                }
                if (!chain.chain.empty())
                {
                    m_kvWaiting.push_back(key);
                }
                if (big && KvBigFree() < static_cast<int64_t>(head.length))
                {
                    KvReq moved = head;
                    moved.nodeCharged = true;
                    m_kvBigQ.push_back(moved);
                }
                else
                {
                    if (big)
                    {
                        KvBigFree() -= static_cast<int64_t>(head.length);
                    }
                    KvStartRead(head);
                }
                progress = true;
            }
        }
        else
        {
            for (auto& entry : m_kvChains)
            {
                int64_t& node = entry.second.free;
                while (!entry.second.chain.empty())
                {
                    const KvReq head = entry.second.chain.front();
                    const uint64_t needed = KvStartCredit(head);
                    const bool big = !KvPerUnit() && head.length >= m_kvBigIoThresholdBytes;
                    // Whole-IO charging: a resize never strands an IO, the chain's credit covers
                    // at least one of its WQEs. Per-unit charging needs one unit only.
                    if (!KvPerUnit() && entry.second.total < static_cast<int64_t>(needed))
                    {
                        node += static_cast<int64_t>(needed) - entry.second.total;
                        entry.second.total = static_cast<int64_t>(needed);
                    }
                    if (node < static_cast<int64_t>(needed))
                    {
                        break;
                    }
                    entry.second.chain.pop_front();
                    if (!KvPerUnit())
                    {
                        node -= static_cast<int64_t>(needed);
                    }
                    if (big && KvBigFree() < static_cast<int64_t>(head.length))
                    {
                        KvReq moved = head;
                        moved.nodeCharged = true;
                        m_kvBigQ.push_back(moved);
                    }
                    else
                    {
                        if (big)
                        {
                            KvBigFree() -= static_cast<int64_t>(head.length);
                        }
                        KvStartRead(head);
                    }
                    progress = true;
                }
            }
        }
    }
    for (auto it = m_kvChains.begin(); it != m_kvChains.end();)
    {
        // A node whose chain is empty and whose credit is all back has nothing left to keep.
        it = it->second.chain.empty() && it->second.free == it->second.total ? m_kvChains.erase(it)
                                                                            : std::next(it);
    }
    KvPumpStarved();
}

void
UbController::KvPumpStarved()
{
    // Credit came back (or the 1825 resized it): the pushes waiting for a unit's credit go again.
    if (m_kvStarved.empty())
    {
        return;
    }
    if (!KvInflightCapEnabled())
    {
        // No rotation: every waiting push is tried once, in task order, as before.
        std::vector<uint64_t> keys;
        keys.reserve(m_kvStarved.size());
        for (const KvStarvedIo& io : m_kvStarved)
        {
            keys.push_back(io.taskKey);
        }
        std::sort(keys.begin(), keys.end());
        m_kvStarved.clear();
        m_kvStarvedIn.clear();
        for (const uint64_t taskKey : keys)
        {
            PumpKvPush(taskKey); // back into m_kvStarved if its unit's credit is still short
        }
        return;
    }
    if (KvIoFifo())
    {
        // Arrival order: the line is in arrival order, so its front is the oldest waiting IO. It is
        // tried; when it takes a unit it goes back to its arrival place and the new front is
        // tried, until every requester with waiting IOs has refused credit since the last unit
        // left. The IOs of a requester that refused are held out of the line until this pass
        // ends (the pass would otherwise walk through all of them) and go back to the front.
        std::vector<KvStarvedIo> held;
        size_t present = m_kvStarvedPerNode.size();
        std::set<uint32_t> failed;
        while (!m_kvStarved.empty() && failed.size() < present)
        {
            const KvStarvedIo io = m_kvStarved.front();
            const uint64_t taskKey = io.taskKey;
            m_kvStarved.pop_front();
            const auto in = m_kvStarvedIn.find(taskKey);
            const uint32_t requester = in != m_kvStarvedIn.end() ? in->second : 0;
            m_kvStarvedIn.erase(in);
            if (--m_kvStarvedPerNode[requester] == 0)
            {
                m_kvStarvedPerNode.erase(requester);
            }
            const auto it = m_kvPushTasks.find(taskKey);
            if (it != m_kvPushTasks.end())
            {
                if (failed.count(requester) != 0)
                {
                    held.push_back(io);
                    continue;
                }
                m_kvUnitCharged = false;
                m_kvPumpFront = true;
                PumpKvPush(taskKey); // back into the line at its arrival place while it still waits
                m_kvPumpFront = false;
                if (m_kvUnitCharged)
                {
                    failed.clear();
                }
                else
                {
                    failed.insert(requester);
                }
            }
        }
        for (auto it = held.rbegin(); it != held.rend(); ++it)
        {
            m_kvStarved.push_front(*it);
            m_kvStarvedIn.emplace(it->taskKey, it->node);
            ++m_kvStarvedPerNode[it->node];
        }
        return;
    }
    const bool skip = KvSkipRefused();
    if (skip)
    {
        // Nothing gives credit back within a round, so an IO whose chain refused a unit of its
        // size or larger since the round began refuses too. Such an IO is not pumped: its visit
        // only turns the line, as its refused pump would.
        std::fill(m_kvChainRefused.begin(), m_kvChainRefused.end(), 0);
        m_kvPoolRefused.clear();
    }
    // Rotation, one round over the line, oldest first; it ends when a whole round took no credit.
    for (size_t waiting = m_kvStarved.size(), failed = 0; !m_kvStarved.empty() && failed < waiting;)
    {
        const KvStarvedIo io = m_kvStarved.front();
        m_kvStarved.pop_front();
        if (skip && KvRefused(io))
        {
            m_kvStarved.push_back(io);
            ++failed;
            waiting = m_kvStarved.size();
            continue;
        }
        m_kvStarvedIn.erase(io.taskKey);
        m_kvUnitCharged = false;
        m_kvPumpFront = true;
        PumpKvPush(io.taskKey); // back into the line: its next unit waits for its turn
        m_kvPumpFront = false;
        failed = m_kvUnitCharged ? 0 : failed + 1;
        waiting = m_kvStarved.size();
        if (skip && !m_kvUnitCharged && m_kvStarvedIn.count(io.taskKey) != 0)
        {
            KvNoteRefusal(io); // it is back in the line: its unit's credit was short
        }
    }
}

bool
UbController::KvSkipRefused()
{
    // Stepping over the IOs that refuse needs the unit's credit to be the only thing a pump
    // can refuse, and credit to come back only between rounds.
    static const bool plain = []() { return !KvInflightGateSsd(); }();
    return plain && !KvSsdCycled() && m_kvFlowCycle <= Time(0);
}

bool
UbController::KvRefused(const KvStarvedIo& io) const
{
    if (io.chain == KV_NO_CHAIN || io.need == 0)
    {
        return false;
    }
    const uint64_t refused = m_kvChainRefused[io.chain];
    if (refused != 0 && refused <= io.need)
    {
        return true;
    }
    if (m_kvChainGranularity == KV_CHAIN_QP)
    {
        const auto pool = m_kvPoolRefused.find(io.node);
        return pool != m_kvPoolRefused.end() && pool->second <= io.need;
    }
    return false;
}

void
UbController::KvNoteRefusal(const KvStarvedIo& io)
{
    uint64_t& refused = m_kvChainRefused[io.chain];
    refused = refused == 0 ? io.need : std::min<uint64_t>(refused, io.need);
    if (m_kvChainGranularity == KV_CHAIN_QP)
    {
        uint64_t& pool = m_kvPoolRefused[io.node];
        pool = pool == 0 ? io.need : std::min<uint64_t>(pool, io.need);
    }
}

void
UbController::KvStarve(uint64_t taskKey)
{
    const auto me = m_kvPushTasks.find(taskKey);
    const uint32_t requester = me != m_kvPushTasks.end() ? me->second.dstNode : 0;
    if (!m_kvStarvedIn.emplace(taskKey, requester).second)
    {
        return;
    }
    KvStarvedIo io;
    io.taskKey = taskKey;
    io.node = requester;
    io.chain = KV_NO_CHAIN;
    if (me != m_kvPushTasks.end())
    {
        // What the in-flight cap's round needs to step the IO over without pumping it: the size
        // of its next unit and the chain that unit takes its credit from.
        const KvPushTask& push = me->second;
        io.need = push.ready.empty() ? 0 : static_cast<uint32_t>(push.ready.front().second);
        if (!(KvIsBig(push.dstNode, push.wqeLength) && m_kvNodeCredit))
        {
            io.chain = KvChainRefusedIdx(KvChainKey(push.dstNode, push.qpn));
        }
    }
    if (KvIoFifo())
    {
        // Arrival order: the line stays sorted by the IOs' arrival wherever an IO starves.
        ++m_kvStarvedPerNode[requester];
        const uint64_t seq = KvIoSeq(taskKey);
        const auto pos = std::upper_bound(
            m_kvStarved.begin(), m_kvStarved.end(), seq,
            [&](const uint64_t arrival, const KvStarvedIo& other) {
                return arrival < KvIoSeq(other.taskKey);
            });
        m_kvStarved.insert(pos, io);
        return;
    }
    m_kvStarved.push_back(io);
}

uint32_t
UbController::KvChainRefusedIdx(uint64_t chainKey)
{
    const auto inserted = m_kvChainIdx.emplace(chainKey, m_kvChainIdx.size());
    if (inserted.second)
    {
        m_kvChainRefused.push_back(0);
    }
    return inserted.first->second;
}

uint64_t
UbController::KvIoSeq(uint64_t taskKey) const
{
    const auto it = m_kvPushTasks.find(taskKey);
    return it != m_kvPushTasks.end() ? it->second.seq : 0;
}

void
UbController::KvStarvedRemove(uint64_t taskKey)
{
    const auto in = m_kvStarvedIn.find(taskKey);
    if (in == m_kvStarvedIn.end())
    {
        return;
    }
    if (KvIoFifo())
    {
        const auto pos = std::find_if(m_kvStarved.begin(), m_kvStarved.end(),
                                      [&](const KvStarvedIo& io) { return io.taskKey == taskKey; });
        if (pos != m_kvStarved.end())
        {
            m_kvStarved.erase(pos);
        }
        const auto count = m_kvStarvedPerNode.find(in->second);
        if (count != m_kvStarvedPerNode.end() && --count->second == 0)
        {
            m_kvStarvedPerNode.erase(count);
        }
    }
    m_kvStarvedIn.erase(in);
}

bool
UbController::KvPerUnit() const
{
    return m_kvChargePerUnit || m_kvNodeCredit;
}

bool
UbController::KvInflightCapEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_INFLIGHT_CAP", on) && on.Get();
    }();
    return enabled;
}

bool
UbController::KvAckCreditEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return KvInflightCapEnabled() && GlobalValue::GetValueByNameFailSafe("UB_KV_ACK_CREDIT", on) &&
               on.Get();
    }();
    return enabled;
}

bool
UbController::KvIoFifo()
{
    static const bool enabled = []() {
        BooleanValue on;
        return KvInflightCapEnabled() && GlobalValue::GetValueByNameFailSafe("UB_KV_IO_FIFO", on) &&
               on.Get();
    }();
    return enabled;
}

bool
UbController::KvQpDcqcnEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_QP_DCQCN", on) && on.Get();
    }();
    return enabled;
}

bool
UbController::KvInflightGateSsd()
{
    static const bool enabled = []() {
        BooleanValue on;
        // Per-QP DCQCN chains are always charged at the SSD: a unit is read only while its QP's
        // chain has room for it.
        return KvQpDcqcnEnabled() ||
               (KvInflightCapEnabled() &&
                GlobalValue::GetValueByNameFailSafe("UB_KV_INFLIGHT_GATE_SSD", on) && on.Get());
    }();
    return enabled;
}

Time
UbController::KvBaseRtt(const KvNodeCc& state) const
{
    if (state.rttWinMin <= Time(0))
    {
        return m_kvNodeInitRtt; // no acknowledged unit yet
    }
    return state.rttPrevWinMin > Time(0) ? std::min(state.rttPrevWinMin, state.rttWinMin)
                                         : state.rttWinMin;
}

void
UbController::KvRttSample(uint32_t requester, Time rtt)
{
    KvNodeCc& state = m_kvNodeCc[requester];
    const Time now = Simulator::Now();
    if (state.rttWinMin <= Time(0) || now - state.rttWinStart > m_kvRttBaseWindow)
    {
        state.rttPrevWinMin = state.rttWinMin;
        state.rttWinMin = rtt;
        state.rttWinStart = now;
        KvResizeNode(requester); // the previous window's least round trip has expired
    }
    else if (rtt < state.rttWinMin)
    {
        state.rttWinMin = rtt;
        if (state.rttPrevWinMin <= Time(0) || rtt < state.rttPrevWinMin)
        {
            KvResizeNode(requester); // a new unloaded round trip: the cap follows it
        }
    }
}

uint64_t
UbController::KvNodeCreditTotal(uint32_t requester) const
{
    if (!KvInflightCapEnabled())
    {
        return m_kvCcCreditBaseBytes + KvCurCredit(requester);
    }
    const auto it = m_kvNodeCc.find(requester);
    if (KvAckCreditEnabled())
    {
        // The node credit formula, rate / 8 * KvNandCycle * alpha / 2: the round trip of its
        // first factor cancels against the second. The rate is the requester's port shared by
        // the 1815es the 1825 reports as sending to it.
        const uint32_t senders = it != m_kvNodeCc.end() ? it->second.ackSenders : 0;
        const double share = static_cast<double>(senders > 0
                                                     ? m_kvAckPortBps.GetBitRate() / senders
                                                     : m_kvInflightShareBps.GetBitRate());
        const double alpha = it != m_kvNodeCc.end() ? it->second.ackAlpha : m_kvAckAlphaInit;
        const double sized = share / 8.0 * m_kvNandCycle.GetSeconds() * alpha / 2.0;
        const uint64_t curcredit =
            std::min<uint64_t>(static_cast<uint64_t>(sized), m_kvCcMaxCreditBytes);
        return m_kvCcCreditBaseBytes + curcredit;
    }
    const Time rtt = it != m_kvNodeCc.end() ? KvBaseRtt(it->second) : m_kvNodeInitRtt;
    // With the SSD read inside the credit (UB_KV_INFLIGHT_GATE_SSD) a unit holds its credit
    // through the SSD access too: the 1815e's measured access time joins the round trip
    // (UB_KV_INFLIGHT_SSD_TIME = avg | max over KvRttBaseWindow; off: the round trip alone).
    const Time ssd = KvInflightSsdTime() != 0 ? KvSsdTimeEstimate() : Time(0);
    const double bytes = static_cast<double>(m_kvInflightShareBps.GetBitRate()) *
                         (rtt + ssd).GetSeconds() / 8.0;
    uint64_t total = static_cast<uint64_t>(bytes) + m_kvInflightMarginBytes;
    if (ssd > Time(0))
    {
        total = std::min(total, m_kvCcMaxCreditBytes);
    }
    // Never below two units: a capped IO pushes its units one at a time.
    return std::max<uint64_t>(total, 2 * m_kvSsdReadUnitBytes);
}

int
UbController::KvInflightSsdTime()
{
    static const int mode = []() {
        StringValue value;
        if (!GlobalValue::GetValueByNameFailSafe("UB_KV_INFLIGHT_SSD_TIME", value))
        {
            return 0;
        }
        return value.Get() == "max" ? 2 : value.Get() == "avg" ? 1 : 0;
    }();
    return mode;
}

Time
UbController::KvSsdTimeEstimate() const
{
    if (KvInflightSsdTime() == 2)
    {
        return std::max(m_kvSsdWinMax, m_kvSsdPrevMax);
    }
    const uint64_t count = m_kvSsdWinCount + m_kvSsdPrevCount;
    return count > 0 ? Seconds((m_kvSsdWinSum + m_kvSsdPrevSum) / static_cast<double>(count))
                     : Time(0);
}

void
UbController::KvSsdTimeSample(Time sojourn)
{
    const Time now = Simulator::Now();
    if (m_kvSsdWinStart <= Time(0) || now - m_kvSsdWinStart > m_kvRttBaseWindow)
    {
        m_kvSsdPrevMax = m_kvSsdWinMax;
        m_kvSsdPrevSum = m_kvSsdWinSum;
        m_kvSsdPrevCount = m_kvSsdWinCount;
        m_kvSsdWinStart = now;
        m_kvSsdWinMax = Time(0);
        m_kvSsdWinSum = 0.0;
        m_kvSsdWinCount = 0;
    }
    m_kvSsdWinMax = std::max(m_kvSsdWinMax, sojourn);
    m_kvSsdWinSum += sojourn.GetSeconds();
    ++m_kvSsdWinCount;
    // The credits follow the estimate once it moved by a sixteenth: what running units hold
    // stays charged.
    const int64_t estimate = KvSsdTimeEstimate().GetNanoSeconds();
    const int64_t applied = m_kvSsdApplied.GetNanoSeconds();
    if (applied <= 0 || estimate >= applied + applied / 16 || estimate <= applied - applied / 16)
    {
        m_kvSsdApplied = NanoSeconds(std::max<int64_t>(estimate, 1));
        for (auto& node : m_kvNodeCc)
        {
            KvResizeNode(node.first);
        }
    }
}

bool
UbController::KvIsBig(uint32_t requester, uint64_t length) const
{
    if (KvInflightCapEnabled())
    {
        return false; // every IO takes the requester's in-flight cap, per unit
    }
    if (!m_kvNodeCredit)
    {
        return length >= m_kvBigIoThresholdBytes;
    }
    // largeioth = curcredit / (beta + 1)
    const double largeIoTh = static_cast<double>(KvCurCredit(requester)) / (m_kvNodeBeta + 1.0);
    return static_cast<double>(length) >= largeIoTh;
}

uint64_t
UbController::KvCurCredit(uint32_t requester) const
{
    const auto it = m_kvNodeCc.find(requester);
    const uint64_t rateBps = it == m_kvNodeCc.end() || it->second.rateBps == 0
                             ? m_kvNodeInitialRate.GetBitRate()
                             : it->second.rateBps;
    const Time rtt = it != m_kvNodeCc.end() && it->second.rtt > Time(0) ? it->second.rtt : m_kvNodeInitRtt;
    // tpgcwnd = sending rate * round trip (bytes)
    const double cwnd = static_cast<double>(rateBps) * rtt.GetSeconds() / 8.0;
    // curcredit = tpgcwnd * readnandcycle / round trip, halved
    const double sized = cwnd * static_cast<double>(m_kvNandCycle.GetNanoSeconds()) /
                         static_cast<double>(std::max<int64_t>(1, rtt.GetNanoSeconds())) * m_kvNodeAlpha / 2.0;
    const uint64_t bytes = sized <= 0.0 ? 0 : static_cast<uint64_t>(sized);
    return std::min(bytes, m_kvCcMaxCreditBytes);
}

void
UbController::KvResizeNode(uint32_t requester)
{
    // The node's credit is readcc_credit_base + curcredit; what running IOs hold stays charged.
    const int64_t total = static_cast<int64_t>(KvNodeCreditTotal(requester));
    if (m_kvChainGranularity == KV_CHAIN_QP)
    {
        // Per-QP chains (scheme 1 sizes each): the node's credit is the pool they share.
        int64_t& pool = KvNodeFree(requester);
        int64_t& poolTotal = m_kvNodeTotal[requester];
        pool += total - poolTotal;
        poolTotal = total;
        KvDequeue();
        return;
    }
    KvChain& chain = m_kvChains[requester];
    chain.base = total;
    int64_t sized = total;
    if (chain.cap >= 0)
    {
        sized = std::min(total, chain.cap); // scheme 1 bounds the node credit
    }
    if (chain.total < 0)
    {
        chain.total = 0;
        chain.free = 0;
    }
    chain.free += sized - chain.total;
    chain.total = sized;
    KvDequeue();
}

void
UbController::OnKvCongestion(uint32_t requester)
{
    if (!m_kvNodeCredit || KvInflightCapEnabled())
    {
        return; // the in-flight cap does not cut a rate: the cap is the whole control
    }
    // As the CTP cuts its rate on a CNP: rate *= 1 - alpha / 2, alpha moves toward 1, and the
    // increase timer runs on regardless of the CNPs.
    KvNodeCc& state = m_kvNodeCc[requester];
    if (state.rateBps == 0)
    {
        state.rateBps = m_kvNodeInitialRate.GetBitRate();
        state.lastCut = Simulator::Now() - m_kvNodeCnpPeriod;
    }
    // The node's QPs each report: within one period the reports count as one congestion.
    if (m_kvNodeCnpPeriod.IsPositive() && Simulator::Now() - state.lastCut < m_kvNodeCnpPeriod)
    {
        return;
    }
    state.lastCut = Simulator::Now();
    state.bytesSinceCut = 0;
    const double cutFactor = 1.0 - state.alpha / 2.0;
    state.rateBps =
        std::max<uint64_t>(1, static_cast<uint64_t>(static_cast<double>(state.rateBps) * cutFactor));
    state.alpha = (1.0 - m_kvNodeAlphaGain) * state.alpha + m_kvNodeAlphaGain;
    if (!state.increaseEvent.IsPending())
    {
        state.increaseEvent = Simulator::Schedule(m_kvNodeRateTimer, &UbController::KvRateIncrease, this,
                                                  requester);
    }
    KvResizeNode(requester);
}

void
UbController::KvRateIncrease(uint32_t requester)
{
    const auto it = m_kvNodeCc.find(requester);
    if (it == m_kvNodeCc.end())
    {
        return;
    }
    KvNodeCc& state = it->second;
    state.increaseEvent = EventId();
    const uint64_t step = state.bytesSinceCut >= m_kvNodeByteThreshold ? m_kvNodeRateHai.GetBitRate()
                                                                      : m_kvNodeRateAi.GetBitRate();
    const uint64_t lineRate = m_kvNodeLineRate.GetBitRate();
    state.rateBps = std::min(state.rateBps + step, lineRate);
    if (state.rateBps < lineRate)
    {
        state.increaseEvent =
            Simulator::Schedule(m_kvNodeRateTimer, &UbController::KvRateIncrease, this, requester);
    }
    else
    {
        state.alpha = 1.0 / 256.0; // back at line rate: the CTP resets alpha
    }
    KvResizeNode(requester);
}

uint64_t
UbController::KvStartCredit(const KvReq& req) const
{
    if (!KvPerUnit())
    {
        return req.length;
    }
    const uint64_t unit = m_kvSsdReadUnitBytes > 0 ? m_kvSsdReadUnitBytes : 4096;
    return std::min(unit, req.length);
}

bool
UbController::KvSsdCycled() const
{
    return m_kvSsdFlowCycle > Time(0) && KvSsdPaced();
}

bool
UbController::KvSsdCycleOpen(uint32_t requester, uint64_t bytes)
{
    // Time division of the SSD reads: in one round a requester may hand the SSD what its share
    // carries in a round, and a round lasts the whole cycle.
    const int64_t cycle = m_kvSsdFlowCycle.GetNanoSeconds();
    const Time now = Simulator::Now();
    if (m_kvSsdCycleStart < Time(0))
    {
        m_kvSsdCycleStart = now;
    }
    else
    {
        const int64_t gone = (now - m_kvSsdCycleStart).GetNanoSeconds();
        const uint64_t rounds = static_cast<uint64_t>(gone / cycle);
        if (rounds > 0)
        {
            m_kvSsdCycleStart += NanoSeconds(rounds * cycle);
            m_kvSsdCycleNo += rounds;
        }
    }
    const uint64_t unitBytes = m_kvSsdReadUnitBytes > 0 ? m_kvSsdReadUnitBytes : 4096;
    // The share is counted in whole read units, at least one.
    uint64_t budget =
        static_cast<uint64_t>(m_kvInflightShareBps.GetBitRate() * 1e-9 * static_cast<double>(cycle) / 8.0);
    budget = std::max<uint64_t>(1, budget / unitBytes) * unitBytes;
    auto used = m_kvSsdUsed.find(requester);
    if (used == m_kvSsdUsed.end() || used->second.first != m_kvSsdCycleNo)
    {
        used = m_kvSsdUsed.insert_or_assign(requester, std::make_pair(m_kvSsdCycleNo, 0)).first;
    }
    if (used->second.second + bytes <= budget)
    {
        used->second.second += bytes;
        return true;
    }
    // Out of its share: it waits for the end of the round. A round always lasts the whole cycle:
    // started early once every requester had used its share, it ended as soon as they had, and
    // requesters that submit together were not paced at all.
    if (!m_kvSsdCycleEvent.IsPending())
    {
        m_kvSsdCycleEvent = Simulator::Schedule(m_kvSsdCycleStart + m_kvSsdFlowCycle - now,
                                                &UbController::KvSsdCycleTick, this);
    }
    return false;
}

void
UbController::KvIoSlotStart(uint32_t requester)
{
    // Large IOs by slot: the flows to one NPU start their large IOs one after another, so the
    // data of at most a few of them is on the way at the same time. This 1815e's flow has its
    // slot once per round of (line rate / share) gaps, at its rank times the gap.
    const auto lineIt = m_kvBigIoWait.find(requester);
    if (lineIt == m_kvBigIoWait.end())
    {
        return;
    }
    // IOs that are gone leave the line.
    while (!lineIt->second.empty() && m_kvPushTasks.find(lineIt->second.front()) == m_kvPushTasks.end())
    {
        lineIt->second.pop_front();
    }
    if (lineIt->second.empty())
    {
        m_kvBigIoWait.erase(lineIt);
        return;
    }
    const int64_t gap = m_kvIoSlotGap.GetNanoSeconds();
    const double flows =
        std::max(1.0, std::round(static_cast<double>(m_kvNodeLineRate.GetBitRate()) /
                                 static_cast<double>(std::max<uint64_t>(1, m_kvInflightShareBps.GetBitRate()))));
    const int64_t round = static_cast<int64_t>(flows) * gap;
    Ptr<Node> node = GetObject<Node>();
    const int64_t rank = node != nullptr ? static_cast<int64_t>(node->GetId()) % static_cast<int64_t>(flows) : 0;
    const int64_t now = Simulator::Now().GetNanoSeconds();
    const int64_t slot = now / round;             // the round the clock is in
    const int64_t start = slot * round + rank * gap; // when this flow's slot in it began
    auto& event = m_kvIoSlotEvent[requester];
    const uint64_t taskKey = lineIt->second.front();
    const KvPushTask& push = m_kvPushTasks[taskKey];
    const bool open = now >= start && m_kvIoSlotUsed[requester] != static_cast<uint64_t>(slot) &&
                      m_kvSsdInflight + push.remaining <= m_kvSsdQueueBytes;
    if (!open)
    {
        const int64_t next = now < start ? start : (slot + 1) * round + rank * gap;
        if (!event.IsPending())
        {
            event = Simulator::Schedule(NanoSeconds(next - now), &UbController::KvIoSlotStart, this, requester);
        }
        return;
    }
    event = EventId();
    lineIt->second.pop_front();
    if (lineIt->second.empty())
    {
        m_kvBigIoWait.erase(lineIt);
    }
    m_kvIoSlotUsed[requester] = static_cast<uint64_t>(slot);
    // The IO is read whole: every unit goes to the SSD now.
    const uint64_t unit = m_kvSsdReadUnitBytes > 0 ? m_kvSsdReadUnitBytes : 4096;
    const uint64_t units = (push.remaining + unit - 1) / unit;
    m_kvPushTasks[taskKey].readsLeft = static_cast<uint32_t>(units);
    m_kvPushTasks[taskKey].unitsTotal = static_cast<uint32_t>(units);
    m_kvPushTasks[taskKey].nextRead = static_cast<uint32_t>(units);
    for (uint64_t unitIndex = 0; unitIndex < units; ++unitIndex)
    {
        KvSubmitReadUnit(taskKey, static_cast<uint32_t>(unitIndex));
        m_kvSsdInflight += std::min(unit, push.remaining - unitIndex * unit);
    }
    // More large IOs wait: the next one is looked for at this flow's next slot.
    if (m_kvBigIoWait.count(requester) != 0)
    {
        event = Simulator::Schedule(NanoSeconds((slot + 1) * round + rank * gap - now),
                                    &UbController::KvIoSlotStart,
                                    this,
                                    requester);
    }
}

void
UbController::KvSsdCycleTick()
{
    // The round ended on time: the reads held back by their requester's share go again.
    KvSsdPump();
}

bool
UbController::KvChargeUnit(const KvPushTask& push, uint64_t bytes)
{
    if (KvSsdCycled())
    {
        return true; // the SSD reads are paced instead: nothing is charged or held at the push
    }
    // One unit leaves: it takes its credit from the requester's chain (and the node's pool with
    // per-QP chains, and the global credit for a big IO) until the 1825 acknowledges it.
    const int64_t need = static_cast<int64_t>(bytes);
    const bool bigIo = KvIsBig(push.dstNode, push.wqeLength);
    // With the node credit a big IO takes the global credit only.
    int64_t* chain =
        bigIo && m_kvNodeCredit ? nullptr : &KvChainFree(KvChainKey(push.dstNode, push.qpn));
    int64_t* pool = m_kvChainGranularity == KV_CHAIN_QP ? &KvNodeFree(push.dstNode) : nullptr;
    int64_t* big = bigIo ? &KvBigFree() : nullptr;
    if ((chain != nullptr && *chain < need) || (pool != nullptr && *pool < need) ||
        (big != nullptr && *big < need))
    {
        return false;
    }
    if (chain != nullptr)
    {
        *chain -= need;
    }
    if (pool != nullptr)
    {
        *pool -= need;
    }
    if (big != nullptr)
    {
        *big -= need;
    }
    return true;
}

void
UbController::KvFlowCycleSync()
{
    // Brings the round counter up to the simulator time.
    const int64_t cycle = m_kvFlowCycle.GetNanoSeconds();
    if (cycle <= 0 || m_kvFlowCycleStart < Time(0))
    {
        return;
    }
    const int64_t gone = (Simulator::Now() - m_kvFlowCycleStart).GetNanoSeconds();
    const uint64_t rounds = static_cast<uint64_t>(gone / cycle);
    if (rounds > 0)
    {
        m_kvFlowCycleStart += NanoSeconds(rounds * cycle);
        m_kvFlowCycleNo += rounds;
    }
}

void
UbController::KvFlowCycleTick()
{
    // The round ended on time: the pushes held back by their requester's share go again.
    KvFlowCycleSync();
    KvPumpStarved();
}

bool
UbController::KvFlowSlotOpen(const KvPushTask& push, uint64_t bytes)
{
    // Time division of the egress: in one round a requester may push what its share carries in a
    // round. Its share is not reserved: once every requester with data has pushed its share the
    // next round starts at once.
    const int64_t cycle = m_kvFlowCycle.GetNanoSeconds();
    if (cycle <= 0)
    {
        return true;
    }
    const Time now = Simulator::Now();
    if (m_kvFlowCycleStart < Time(0))
    {
        m_kvFlowCycleStart = now;
    }
    else
    {
        KvFlowCycleSync();
    }
    // The share is counted in whole read units, at least one: a share smaller than a unit would
    // let nobody push, so no round could ever start.
    const uint64_t unitBytes = m_kvSsdReadUnitBytes > 0 ? m_kvSsdReadUnitBytes : 4096;
    uint64_t budget =
        static_cast<uint64_t>(m_kvInflightShareBps.GetBitRate() * 1e-9 * static_cast<double>(cycle) / 8.0);
    budget = std::max<uint64_t>(1, budget / unitBytes) * unitBytes;
    auto used = m_kvFlowUsed.find(push.dstNode);
    if (used == m_kvFlowUsed.end() || used->second.first != m_kvFlowCycleNo)
    {
        used = m_kvFlowUsed.insert_or_assign(push.dstNode, std::make_pair(m_kvFlowCycleNo, 0)).first;
    }
    if (used->second.second + bytes <= budget)
    {
        return true;
    }
    // Out of its share: a new round only if nobody with data still has some.
    for (const auto& task : m_kvPushTasks)
    {
        const KvPushTask& other = task.second;
        if (other.ready.empty() && other.readsLeft == 0 && other.nextRead >= other.unitsTotal)
        {
            continue;
        }
        const auto o = m_kvFlowUsed.find(other.dstNode);
        if (o == m_kvFlowUsed.end() || o->second.first != m_kvFlowCycleNo || o->second.second < budget)
        {
            // Someone may still push: this IO waits for the end of the round.
            if (!m_kvFlowCycleEvent.IsPending())
            {
                m_kvFlowCycleEvent = Simulator::Schedule(m_kvFlowCycleStart + m_kvFlowCycle - now,
                                                         &UbController::KvFlowCycleTick, this);
            }
            return false;
        }
    }
    m_kvFlowCycleStart = now;
    ++m_kvFlowCycleNo;
    used->second = std::make_pair(m_kvFlowCycleNo, 0);
    return true;
}

void
UbController::KvUnchargeUnit(const KvPushTask& push, uint64_t bytes)
{
    // The mirror of KvChargeUnit, for a unit that was charged at the SSD and is dropped before
    // it is pushed (no data leaves, so no ack will give the credit back).
    const bool bigIo = KvIsBig(push.dstNode, push.wqeLength);
    if (!(bigIo && m_kvNodeCredit))
    {
        KvChainFree(KvChainKey(push.dstNode, push.qpn)) += static_cast<int64_t>(bytes);
    }
    if (m_kvChainGranularity == KV_CHAIN_QP)
    {
        KvNodeFree(push.dstNode) += static_cast<int64_t>(bytes);
    }
    if (bigIo)
    {
        KvBigFree() += static_cast<int64_t>(bytes);
    }
}

void
UbController::KvReturnCredit(const KvAckRecord& record, uint64_t bytes)
{
    // The requester's NIC took the data: its credit is free again, from the requester's chain
    // and, for a big IO, from the global credit.
    if (KvSsdCycled())
    {
        return; // nothing was charged for this unit (see KvChargeUnit)
    }
    if (!(record.big && m_kvNodeCredit))
    {
        KvChainFree(KvChainKey(record.client, record.qpn)) += static_cast<int64_t>(bytes);
    }
    if (m_kvChainGranularity == KV_CHAIN_QP)
    {
        KvNodeFree(record.client) += static_cast<int64_t>(bytes);
    }
    if (record.big)
    {
        KvBigFree() += static_cast<int64_t>(bytes);
    }
}

void
UbController::OnKvAck(uint32_t taskId, uint32_t offset, uint32_t bytes, uint64_t word)
{
    // The ack names one pushed frame by its start within the request; the record of the IO
    // that holds that byte frees the frame's credit once.
    bool freed = false;
    bool infoTaken = false;
    const auto range = m_kvAckByTask.equal_range(taskId);
    for (auto it = range.first; it != range.second;)
    {
        const auto record = m_kvAckRecords.find(it->second);
        if (record == m_kvAckRecords.end())
        {
            it = m_kvAckByTask.erase(it);
            continue;
        }
        if (offset < record->second.offset ||
            offset - record->second.offset >= record->second.length)
        {
            ++it;
            continue;
        }
        const uint64_t from = offset - record->second.offset;
        if (record->second.released.insert(static_cast<uint32_t>(from)).second)
        {
            const uint64_t frameBytes = std::min<uint64_t>(bytes, record->second.length - from);
            if (m_kvNodeCredit)
            {
                // The acknowledged frame starts a unit: push to ack is one round trip of the node.
                const auto push = m_kvPushTasks.find(record->second.pushKey);
                if (push != m_kvPushTasks.end())
                {
                    const auto t = push->second.unitTimes.find(static_cast<uint32_t>(from));
                    if (t != push->second.unitTimes.end())
                    {
                        // Take the sample out first: the round-trip update resizes the credit and
                        // pumps the waiting IOs, which may finish and free this very IO.
                        const Time pushed = t->second;
                        push->second.unitTimes.erase(t);
                        const Time rtt = Simulator::Now() - pushed;
                        if (KvInflightCapEnabled())
                        {
                            KvRttSample(record->second.client, rtt);
                        }
                        m_kvNodeCc[record->second.client].rtt = rtt;
                    }
                }
            }
            if (KvAckCreditEnabled())
            {
                KvNodeCc& state = m_kvNodeCc[record->second.client];
                state.ackInflight = state.ackInflight > frameBytes ? state.ackInflight - frameBytes : 0;
                state.ackLastAck = Simulator::Now();
            }
            if (KvAckCreditEnabled() && !infoTaken)
            {
                // The 1825's word is about the requester, the same for every frame of the ack.
                infoTaken = true;
                KvAckInfo(record->second.client, word);
            }
            KvReturnCredit(record->second, frameBytes);
            record->second.releasedBytes += frameBytes;
            freed = true;
        }
        if (record->second.releasedBytes >= record->second.length)
        {
            m_kvAckRecords.erase(record);
            it = m_kvAckByTask.erase(it);
            continue;
        }
        ++it;
    }
    if (freed)
    {
        if (KvInflightGateSsd() && !m_kvSsdWait.empty())
        {
            KvSsdPump(); // in-flight gate at the SSD: a unit's credit is back, the SSD may read
        }
        KvDequeue();
    }}

void
UbController::KvAckInfo(uint32_t requester, uint64_t word)
{
    // The word of an ack: the 1815es the 1825 sees sending to the requester size the rate; a
    // congested word cuts alpha, any other lets it grow again after KvAckAlphaTimer.
    KvNodeCc& state = m_kvNodeCc[requester];
    const uint32_t senders = static_cast<uint32_t>(word & UB_KV_ACK_SENDERS_MASK);
    if (senders > 0 && senders != state.ackSenders)
    {
        state.ackSenders = senders;
        KvResizeNode(requester);
        KvAckCreditLog(requester, "senders");
    }
    if (word & UB_KV_ACK_CONGESTED)
    {
        KvAckCongestion(requester);
        return;
    }
    // Credit is worth more only while the requester's port still has room: at or above
    // KvAckGrowUtilization (sixteenths of its line rate) alpha stays where it is.
    const uint32_t full = static_cast<uint32_t>((word & UB_KV_ACK_FULL_MASK) >> UB_KV_ACK_FULL_SHIFT);
    if (full > m_kvAckGrowUtilization)
    {
        if (state.ackGrowEvent.IsPending())
        {
            Simulator::Cancel(state.ackGrowEvent);
            state.ackGrowEvent = EventId();
        }
        return;
    }
    if (!state.ackGrowEvent.IsPending() && state.ackAlpha < 1.0)
    {
        state.ackGrowEvent =
            Simulator::Schedule(m_kvAckAlphaTimer, &UbController::KvAckGrow, this, requester);
    }
}

void
UbController::KvAckCongestion(uint32_t requester)
{
    KvNodeCc& state = m_kvNodeCc[requester];
    if (state.ackGrowEvent.IsPending())
    {
        Simulator::Cancel(state.ackGrowEvent);
        state.ackGrowEvent = EventId();
    }
    const Time now = Simulator::Now();
    // However the congestion is reported, the reports within KvNodeCnpPeriod count as one.
    if (!state.ackLastCut.IsZero() && now - state.ackLastCut < m_kvNodeCnpPeriod)
    {
        return;
    }
    state.ackLastCut = now;
    const double alpha = std::max(state.ackAlpha / 2.0, m_kvAckAlphaInit);
    if (alpha != state.ackAlpha)
    {
        state.ackAlpha = alpha;
        KvResizeNode(requester);
        KvAckCreditLog(requester, "cut");
    }
    else
    {
        KvAckCreditLog(requester, "congested"); // already at the least alpha
    }
}

void
UbController::KvAckCreditLog(uint32_t requester, const char* event)
{
    const auto it = m_kvNodeCc.find(requester);
    if (it == m_kvNodeCc.end())
    {
        return;
    }
    utils::UbUtils::KvAckCreditNotify(GetObject<Node>()->GetId(),
                                      requester,
                                      event,
                                      it->second.ackSenders,
                                      static_cast<uint32_t>(std::lround(1.0 / it->second.ackAlpha)),
                                      it->second.ackInflight,
                                      KvNodeCreditTotal(requester));
}

void
UbController::KvAckCheck(uint32_t requester)
{
    const auto it = m_kvNodeCc.find(requester);
    if (it == m_kvNodeCc.end())
    {
        return;
    }
    KvNodeCc& state = it->second;
    state.ackCheckEvent = EventId();
    if (state.ackInflight == 0)
    {
        return;
    }
    // Units are on the way and none was acknowledged for a round trip's worth of time: the 1825
    // has nothing to send back, which is the congestion its word cannot report.
    if (Simulator::Now() - state.ackLastAck >= m_kvAckTimeout)
    {
        KvAckCongestion(requester);
    }
    state.ackCheckEvent =
        Simulator::Schedule(m_kvAckTimeout, &UbController::KvAckCheck, this, requester);
}

void
UbController::KvAckGrow(uint32_t requester)
{
    const auto it = m_kvNodeCc.find(requester);
    if (it == m_kvNodeCc.end())
    {
        return;
    }
    KvNodeCc& state = it->second;
    state.ackGrowEvent = EventId();
    state.ackAlpha = std::min(1.0, state.ackAlpha * m_kvAckAlphaGrow);
    KvResizeNode(requester);
    KvAckCreditLog(requester, "grow");
    // An idle requester stops growing: it starts again from the first ack of its next units.
    if (state.ackAlpha < 1.0 && state.ackInflight > 0)
    {
        state.ackGrowEvent =
            Simulator::Schedule(m_kvAckAlphaTimer, &UbController::KvAckGrow, this, requester);
    }
}

void
UbController::KvQueueCheck()
{
    KvDequeue();
    KvScheduleCheck();
}

void
UbController::OnKvCredit(uint32_t requester, uint32_t qpn, uint64_t total)
{    // The 1825 resizes a QP's credit: what running IOs hold stays charged, the rest of the new
    // size is free (a smaller size may leave the IOs over-committed until their reads finish).
    const int64_t size = static_cast<int64_t>(total);
    if (qpn == UB_KV_CREDIT_GLOBAL)
    {
        // Each 1825 grants its share of the global credit; the 1815e's global credit is their sum.
        const int64_t granted = size;
        const auto it = m_kvBigPerGateway.find(requester);
        const int64_t before = it == m_kvBigPerGateway.end() ? 0 : it->second;
        m_kvBigPerGateway[requester] = granted;
        const int64_t delta = granted - before;
        m_kvBigTotal += delta;
        KvBigFree() += delta;
    }
    else
    {
        const uint64_t key = KvChainKey(requester, qpn);
        KvChainFree(key); // applies the configured size on first use
        KvChain& chain = m_kvChains[key];
        int64_t sized = size;
        if (KvQpDcqcnEnabled())
        {
            // The word is the 1825's DCQCN rate of the QP in Mbit/s: the QP's chain may hold the
            // rate for half a NAND cycle (what the SSD reads meanwhile), never more than the
            // node credit's cap or the static chain credit, never less than two units.
            const double bytes = static_cast<double>(total) * 1e6 / 8.0 *
                                 m_kvNandCycle.GetSeconds() / 2.0;
            sized = std::clamp<int64_t>(static_cast<int64_t>(bytes),
                                        static_cast<int64_t>(2 * m_kvSsdReadUnitBytes),
                                        static_cast<int64_t>(std::min(m_kvCcMaxCreditBytes,
                                                                      m_kvChainCreditBytes)));
        }
        if (m_kvNodeCredit && m_kvChainGranularity == KV_CHAIN_NODE)
        {
            // Both schemes on one chain: the node credit is the size, scheme 1 only bounds it.
            chain.cap = size;
            if (chain.base >= 0)
            {
                sized = std::min(size, chain.base);
            }
        }
        chain.free += sized - chain.total;
        chain.total = sized;
    }
    KvDequeue();
}

void
UbController::KvScheduleCheck()
{
    if (m_kvQueueEvent.IsPending())
    {
        return;
    }
    if (m_kvChains.empty() && m_kvBigQ.empty() && m_kvPushTasks.empty())
    {
        return;
    }
    m_kvQueueEvent =
        Simulator::Schedule(m_kvQueueCheckInterval, &UbController::KvQueueCheck, this);
}

void
UbController::SubmitKvRead(uint64_t taskKey)
{
    const auto it = m_kvPushTasks.find(taskKey);
    if (it == m_kvPushTasks.end())
    {
        return;
    }
    if (KvInflightGateSsd() && it->second.unitsPrecharged > 0)
    {
        // A unit the old read charged at the SSD and never pushed has no ack to free it.
        const uint64_t unit = m_kvSsdReadUnitBytes > 0 ? m_kvSsdReadUnitBytes : 4096;
        KvUnchargeUnit(it->second, it->second.unitsPrecharged * unit);
        it->second.unitsPrecharged = 0;
    }
    it->second.ready.clear();
    it->second.unitsPushed = 0;
    Ptr<UbSsd> ssd = GetUbSsd();
    if (ssd == nullptr)
    {
        it->second.readsLeft = 1;
        it->second.unitsTotal = 1;
        Simulator::Schedule(MicroSeconds(50), &UbController::OnKvReadUnit, this, taskKey, 0u);
        return;
    }
    // The IO is read from the SSD in units, all issued at once; each unit is pushed on its own
    // as soon as it is back (the IO's units are not merged).
    const uint64_t unit = m_kvSsdReadUnitBytes > 0 ? m_kvSsdReadUnitBytes : 4096;
    uint64_t left = it->second.remaining;
    it->second.readsLeft = static_cast<uint32_t>((left + unit - 1) / unit);
    it->second.unitsTotal = it->second.readsLeft;
    if (KvSsdPaced())
    {
        if (m_kvIoSlotGap > Time(0) && it->second.remaining >= m_kvIoSlotMinBytes)
        {
            // A large IO is read whole, in its flow's slot.
            it->second.readsLeft = 0;
            it->second.nextRead = 0;
            m_kvBigIoWait[it->second.dstNode].push_back(taskKey);
            KvIoSlotStart(it->second.dstNode);
            return;
        }
        // The IO waits for its share of the queue; KvSsdPump hands out its units.
        it->second.readsLeft = 0;
        it->second.nextRead = 0;
        m_kvSsdWait[it->second.dstNode].push_back(taskKey);
        KvSsdPump();
        return;
    }
    // Read ahead a bounded number of units (all of them when KvSsdReadAheadUnits is 0): the
    // rest is handed to the SSD as units come back, so the IO's units do not pile up there.
    const uint32_t ahead = KvInflightCapEnabled() ? m_kvSsdReadAheadUnits : 0;
    const uint32_t first = ahead > 0 ? std::min<uint32_t>(ahead, it->second.unitsTotal)
                                     : it->second.unitsTotal;
    it->second.readsLeft = first;
    it->second.nextRead = first;
    for (uint32_t unitIndex = 0; unitIndex < first; ++unitIndex)
    {
        KvSubmitReadUnit(taskKey, unitIndex);
    }
}

void
UbController::KvSubmitReadUnit(uint64_t taskKey, uint32_t unitIndex)
{
    const auto it = m_kvPushTasks.find(taskKey);
    Ptr<UbSsd> ssd = GetUbSsd();
    if (it == m_kvPushTasks.end() || ssd == nullptr)
    {
        return;
    }
    const uint64_t unit = m_kvSsdReadUnitBytes > 0 ? m_kvSsdReadUnitBytes : 4096;
    const uint64_t from = static_cast<uint64_t>(unitIndex) * unit;
    if (KvInflightSsdTime() != 0)
    {
        m_kvSsdIssued[{taskKey, unitIndex}] = Simulator::Now();
    }
    ssd->SubmitRead(static_cast<uint32_t>((taskKey >> 8) * 64 + (taskKey & 0xFF)),
                    std::min(unit, it->second.remaining - from),
                    MakeCallback(&UbController::OnKvReadUnit, this, taskKey, unitIndex),
                    true);
}

bool
UbController::KvSsdPaced() const
{
    // Per-QP DCQCN chains take their credit at the SSD too, so their units go through the pump;
    // without the in-flight cap the queue and the read ahead are unbounded and the chain's credit
    // is the only limit.
    if (KvQpDcqcnEnabled())
    {
        return true;
    }
    return KvInflightCapEnabled() && m_kvSsdQueueBytes > 0 && m_kvSsdReadAheadUnits > 0;
}

void
UbController::KvSsdPump()
{
    const uint64_t unit = m_kvSsdReadUnitBytes > 0 ? m_kvSsdReadUnitBytes : 4096;
    const uint32_t ahead =
        m_kvSsdReadAheadUnits > 0 ? m_kvSsdReadAheadUnits : std::numeric_limits<uint32_t>::max();
    const uint64_t queueBytes =
        m_kvSsdQueueBytes > 0 ? m_kvSsdQueueBytes : std::numeric_limits<uint64_t>::max();
    bool progress = true;
    while (progress && !m_kvSsdWait.empty() && m_kvSsdInflight + unit <= queueBytes)
    {
        progress = false;
        // One turn per requester, round robin from the one served last: a requester's backlog
        // never holds up the others' first units.
        auto it = m_kvSsdWait.upper_bound(m_kvSsdCursor);
        for (size_t turns = m_kvSsdWait.size(); turns > 0 && !m_kvSsdWait.empty(); --turns)
        {
            if (it == m_kvSsdWait.end())
            {
                it = m_kvSsdWait.begin();
            }
            std::deque<uint64_t>& line = it->second;
            // Heads that are gone or fully handed to the SSD leave the line.
            while (!line.empty())
            {
                const auto head = m_kvPushTasks.find(line.front());
                if (head == m_kvPushTasks.end() || head->second.nextRead >= head->second.unitsTotal)
                {
                    line.pop_front();
                }
                else
                {
                    break;
                }
            }
            if (line.empty())
            {
                it = m_kvSsdWait.erase(it);
                continue;
            }
            uint64_t taskKey = line.front();
            if (KvIoFifo())
            {
                // Arrival order: the first IO of the line that can still take a unit gets it and
                // keeps its place. The IOs behind it only read ahead (at most `ahead` units each)
                // while it has no room, so a queued request never slows the one before it.
                bool found = false;
                for (const uint64_t candidate : line)
                {
                    const auto cand = m_kvPushTasks.find(candidate);
                    if (cand != m_kvPushTasks.end() && cand->second.nextRead < cand->second.unitsTotal &&
                        cand->second.readsLeft + cand->second.ready.size() < ahead)
                    {
                        taskKey = candidate;
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    ++it;
                    continue;
                }
            }
            if (!KvIoFifo() && KvSsdCycled())
            {
                // The requester's QPs take turns: the first IO of a QP other than the one served
                // last comes to the head of the line.
                const uint32_t last = m_kvSsdLastQpn[it->first];
                for (size_t k = 0; k < line.size(); ++k)
                {
                    const auto cand = m_kvPushTasks.find(line[k]);
                    if (cand != m_kvPushTasks.end() && cand->second.qpn != last &&
                        cand->second.nextRead < cand->second.unitsTotal)
                    {
                        for (size_t j = 0; j < k; ++j)
                        {
                            line.push_back(line.front());
                            line.pop_front();
                        }
                        break;
                    }
                }
                taskKey = line.front();
            }
            KvPushTask& push = m_kvPushTasks[taskKey];
            // Time division of the SSD reads: the unit needs its requester's share of the round.
            const bool ssdTurn =
                push.nextRead < push.unitsTotal && push.readsLeft + push.ready.size() < ahead &&
                (!KvSsdCycled() || KvSsdCycleOpen(it->first, unit));
            if (push.readsLeft + push.ready.size() < ahead && ssdTurn)
            {
                const uint64_t unitBytes =
                    std::min(unit, push.remaining - static_cast<uint64_t>(push.nextRead) * unit);
                if (KvSsdCycled())
                {
                    m_kvSsdLastQpn[it->first] = push.qpn;
                }
                // In-flight gate at the SSD: the unit takes its flow's in-flight credit here and
                // holds it until its data is acknowledged. No room: the IO stays in its line and
                // the next requester is tried; the credit of an ack brings the pump back.
                if (KvInflightGateSsd() && !KvChargeUnit(push, unitBytes))
                {
                    // not this time
                }
                else
                {
                    KvSubmitReadUnit(taskKey, push.nextRead++);
                    ++push.readsLeft;
                    if (KvInflightGateSsd())
                    {
                        ++push.unitsPrecharged;
                    }
                    m_kvSsdInflight += unitBytes;
                    m_kvSsdCursor = it->first;
                    progress = true;
                }
            }
            // Its read-ahead is out: behind the requester's other IOs.
            if (!KvIoFifo())
            {
                line.push_back(taskKey);
                line.pop_front();
            }
            if (m_kvSsdInflight + unit > queueBytes)
            {
                break;
            }
            ++it;
        }
    }
}

void
UbController::OnKvReadUnit(uint64_t taskKey, uint32_t unitIndex)
{
    if (KvInflightSsdTime() != 0)
    {
        const auto issued = m_kvSsdIssued.find({taskKey, unitIndex});
        if (issued != m_kvSsdIssued.end())
        {
            const Time sojourn = Simulator::Now() - issued->second;
            m_kvSsdIssued.erase(issued);
            KvSsdTimeSample(sojourn);
        }
    }
    const auto it = m_kvPushTasks.find(taskKey);
    if (it == m_kvPushTasks.end())
    {
        return;
    }
    // The unit is back from the SSD: it leaves on its own, in the order the units complete. The
    // IO's credit stays taken until the 1825 acknowledges the unit's data (OnKvAck).
    KvPushTask& push = it->second;
    const uint64_t unit = m_kvSsdReadUnitBytes > 0 ? m_kvSsdReadUnitBytes : 4096;
    const uint64_t from = std::min(static_cast<uint64_t>(unitIndex) * unit, push.remaining);
    push.ready.emplace_back(from, std::min(unit, push.remaining - from));
    --push.readsLeft;
    if (!KvSsdPaced() && push.nextRead < push.unitsTotal)
    {
        // Bounded read ahead: the unit that came back frees a place for the next one.
        ++push.readsLeft;
        KvSubmitReadUnit(taskKey, push.nextRead++);
    }
    PumpKvPush(taskKey);
}

void
UbController::KvIoDone(uint64_t taskKey)
{
    // The last unit of the IO is out. A batch's completion goes to the requester once its last
    // IO is out; the IO's credit stays with its KvAckRecord until the 1825 acknowledges the data.
    const auto it = m_kvPushTasks.find(taskKey);
    if (it == m_kvPushTasks.end())
    {
        return;
    }
    KvPushTask& push = it->second;
    // The IO is over: it leaves the starved line, so a pump pass that runs while it completes
    // (KvDequeue below) does not try it a second time.
    if (KvIoFifo())
    {
        KvStarvedRemove(taskKey);
    }
    if (push.ioCount > 1 && --m_kvBatchLeft[push.taskId] > 0)
    {
        m_kvPushTasks.erase(it);
        KvDequeue();
        return;
    }
    m_kvBatchLeft.erase(push.taskId);
    UbKvHeader done;
    done.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_CQE));
    done.SetVl(push.vl);
    done.SetLength(static_cast<uint32_t>(push.wqeLength * push.ioCount));
    done.SetTaskId(push.taskId);
    done.SetQpn(push.qpn);
    Ptr<Packet> packet = Create<Packet>(0);
    packet->AddHeader(done);
    UbCna16NetworkHeader cnaHeader;
    cnaHeader.SetScna(static_cast<uint16_t>(utils::NodeIdToCna16(GetObject<Node>()->GetId())));
    cnaHeader.SetDcna(static_cast<uint16_t>(utils::NodeIdToCna16(push.dstNode)));
    cnaHeader.SetServiceLevel(push.vl);
    cnaHeader.SetNlp(UB_CNA_NLP_KVPUSH);
    packet->AddHeader(cnaHeader);
    UbDataLink::AddPacketHeader(packet,
                                false,
                                false,
                                push.vl,
                                push.vl,
                                RoutingType::PER_FLOW_SHORTEST_PATHS,
                                UbDatalinkHeaderConfig::PACKET_CNA16);
    // The completion leaves on the port the data left on, behind the data.
    Ptr<Node> node = GetObject<Node>();
    Ptr<UbPort> port =
        (push.ubPort < (node != nullptr ? node->GetNDevices() : 0))
            ? DynamicCast<UbPort>(node->GetDevice(push.ubPort))
            : nullptr;
    if (port == nullptr)
    {
        port = FirstKvUbPort();
    }
    Ptr<UbCtpTransportService> service = GetCtpTransportService();
    if (port != nullptr && service != nullptr)
    {
        service->SendRawFrame(packet, port->GetIfIndex(), push.vl);
    }
    if (KvAsuQueueEnabled())
    {
        KvDequeue();
    }
    // A re-read queued for the task while it was pushing runs next.
    if (!push.rereads.empty())
    {
        push.offset = std::get<0>(push.rereads.front());
        push.remaining = std::get<1>(push.rereads.front());
        push.ubPort = std::get<2>(push.rereads.front());
        push.rereads.pop();
        SubmitKvRead(taskKey);
        return;
    }
    if (KvIoFifo())
    {
        KvStarvedRemove(taskKey);
    }
    m_kvPushTasks.erase(it);
}

void
UbController::PumpKvPush(uint64_t taskKey)
{
    const auto it = m_kvPushTasks.find(taskKey);
    if (it == m_kvPushTasks.end())
    {
        return;
    }
    KvPushTask& push = it->second;
    Ptr<Node> node = GetObject<Node>();
    Ptr<UbPort> port =
        (push.ubPort < (node != nullptr ? node->GetNDevices() : 0))
            ? DynamicCast<UbPort>(node->GetDevice(push.ubPort))
            : nullptr;
    if (port == nullptr)
    {
        port = FirstKvUbPort();
    }
    if (port == nullptr)
    {
        return;
    }
    Ptr<UbCtpTransportService> service = GetCtpTransportService();
    if (service == nullptr)
    {
        return;
    }
    // Units leave one frame at a time from the head of the ready queue; a unit's frames stay
    // back to back so the head unit is whole on the wire before the next one starts.
    while (!push.ready.empty())
    {
        auto& [from, left] = push.ready.front();
        const uint64_t unitBytes = left;
        // Per-unit charging: the unit takes its credit once, when it first reaches the head.
        if (KvPerUnit() && !push.unitCharged)
        {
            if (KvInflightGateSsd() && push.unitsPrecharged > 0)
            {
                // Charged when it was handed to the SSD: the unit takes no credit again.
                --push.unitsPrecharged;
                m_kvUnitCharged = true;
            }
            else
            {
                // In-flight cap: a unit that comes back from the SSD while other IOs wait for the
                // cap goes behind them instead of taking the credit they wait for. In arrival
                // order (UB_KV_IO_FIFO) only an older IO makes it wait.
                bool olderWaiting = !m_kvStarved.empty() && m_kvStarved.front().taskKey != taskKey;
                if (olderWaiting && KvIoFifo())
                {
                    const auto front = m_kvPushTasks.find(m_kvStarved.front().taskKey);
                    olderWaiting = front != m_kvPushTasks.end() && front->second.seq < push.seq;
                }
                if (KvInflightCapEnabled() && !m_kvPumpFront && olderWaiting)
                {
                    KvStarve(taskKey);
                    return;
                }
                if (!KvFlowSlotOpen(push, left))
                {
                    KvStarve(taskKey); // pumped again when its requester's share of the round is free
                    return;
                }
                if (!KvChargeUnit(push, left))
                {
                    KvStarve(taskKey); // pumped again when credit comes back
                    return;
                }
                m_kvUnitCharged = true;
                if (m_kvFlowCycle > Time(0))
                {
                    m_kvFlowUsed[push.dstNode] = {m_kvFlowCycleNo, m_kvFlowUsed[push.dstNode].second + left};
                }
            }
            push.unitCharged = true;
            if (m_kvNodeCredit)
            {
                push.unitTimes[static_cast<uint32_t>(from)] = Simulator::Now();
                m_kvNodeCc[push.dstNode].bytesSinceCut += left;
            }
            if (KvAckCreditEnabled())
            {
                KvNodeCc& state = m_kvNodeCc[push.dstNode];
                if (state.ackInflight == 0)
                {
                    if (state.ackAlpha != m_kvAckAlphaInit &&
                        Simulator::Now() - state.ackLastAck > m_kvAckAlphaTimer)
                    {
                        // Idle since the last growth: the next units start from the least alpha.
                        state.ackAlpha = m_kvAckAlphaInit;
                        KvResizeNode(push.dstNode);
                        KvAckCreditLog(push.dstNode, "idle");
                    }
                    state.ackLastAck = Simulator::Now(); // the unit's own round trip is not late
                    if (!state.ackCheckEvent.IsPending())
                    {
                        state.ackCheckEvent = Simulator::Schedule(m_kvAckTimeout, &UbController::KvAckCheck,
                                                                  this, push.dstNode);
                    }
                }
                state.ackInflight += left;
            }
        }
        while (left > 0)
        {
            const uint32_t frameBytes = static_cast<uint32_t>(std::min<uint64_t>(left, 4096));
            const uint32_t offset = static_cast<uint32_t>(push.offset + from);
            UbKvHeader kv;
            kv.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_DATA));
            kv.SetVl(push.vl);
            kv.SetLength(frameBytes);
            kv.SetTaskId(push.taskId);
            kv.SetOffset(offset);
            kv.SetSeq(offset / 4096);
            kv.SetQpn(push.qpn);
            Ptr<Packet> packet = Create<Packet>(frameBytes);
            packet->AddHeader(kv);
            UbCna16NetworkHeader cnaHeader;
            cnaHeader.SetScna(static_cast<uint16_t>(utils::NodeIdToCna16(node->GetId())));
            cnaHeader.SetDcna(static_cast<uint16_t>(utils::NodeIdToCna16(push.dstNode)));
            cnaHeader.SetServiceLevel(push.vl);
            cnaHeader.SetNlp(UB_CNA_NLP_KVPUSH);
            packet->AddHeader(cnaHeader);
            UbDataLink::AddPacketHeader(packet,
                                        false,
                                        false,
                                        push.vl,
                                        push.vl,
                                        RoutingType::PER_FLOW_SHORTEST_PATHS,
                                        UbDatalinkHeaderConfig::PACKET_CNA16);
            // UB_KV_CTP_CC: the frame leaves under the CTP sender rate control of (requester, VL).
            const bool ctpCc = KvCtpCcEnabled();
            if (ctpCc && service->IsKvFrameLimited(push.dstNode, push.vl))
            {
                Simulator::Schedule(service->GetKvFrameWaitTime(push.dstNode, push.vl),
                                    &UbController::PumpKvPush,
                                    this,
                                    taskKey);
                return;
            }
            if (!service->SendRawFrame(packet, port->GetIfIndex(), push.vl))
            {
                // no link credit right now: the retry continues with the rest of this unit
                Simulator::Schedule(MicroSeconds(1), &UbController::PumpKvPush, this, taskKey);
                return;
            }
            if (ctpCc)
            {
                service->OnKvFrameSent(push.dstNode, push.vl, static_cast<uint32_t>(packet->GetSize()));
            }
            from += frameBytes;
            left -= frameBytes;
        }
        push.ready.pop_front();
        push.unitCharged = false;
        ++push.unitsPushed;
        if (KvSsdPaced())
        {
            // The unit left the 1815e: its place goes to the next IO waiting for the SSD.
            m_kvSsdInflight = m_kvSsdInflight > unitBytes ? m_kvSsdInflight - unitBytes : 0;
            if (!m_kvSsdWait.empty())
            {
                KvSsdPump();
            }
        }
        if (KvInflightCapEnabled() && !push.ready.empty())
        {
            // This IO's next unit goes to the back of the line: the credit that comes back goes
            // to the next IO in line, and this one is pumped again when its turn is back.
            KvStarve(taskKey);
            return;
        }
    }
    if (push.readsLeft == 0 && push.unitsPushed >= push.unitsTotal)
    {
        KvIoDone(taskKey);
    }
}

} // namespace ns3
