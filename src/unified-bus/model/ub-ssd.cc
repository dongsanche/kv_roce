// SPDX-License-Identifier: GPL-2.0-only
#include "ns3/ub-ssd.h"
#include "ns3/ub-utils.h"

#include "ns3/double.h"
#include "ns3/log.h"
#include "ns3/simulator.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("UbSsd");

NS_OBJECT_ENSURE_REGISTERED(UbSsd);

TypeId
UbSsd::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::UbSsd")
            .SetParent<Object>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbSsd>()
            .AddAttribute("ReadLatency",
                          "Median SSD read access latency per transaction (the latency itself is "
                          "log-normal around this median).",
                          TimeValue(MicroSeconds(73)),
                          MakeTimeAccessor(&UbSsd::m_readLatency),
                          MakeTimeChecker())
            .AddAttribute("WriteLatency",
                          "Median SSD write access latency per transaction.",
                          TimeValue(MicroSeconds(80)),
                          MakeTimeAccessor(&UbSsd::m_writeLatency),
                          MakeTimeChecker())
            .AddAttribute("LatencySigma",
                          "Sigma of the log-normal access latency: p99 is about exp(2.33 sigma) "
                          "times the median.",
                          DoubleValue(0.36),
                          MakeDoubleAccessor(&UbSsd::m_latencySigma),
                          MakeDoubleChecker<double>(0.0, 3.0))
            .AddAttribute("LatencySigmaLoadDelta",
                          "Extra sigma of the access latency once the device carries LatencySigmaLoadTo "
                          "units in flight (interleaving conflicts grow with the queue).",
                          DoubleValue(0.04),
                          MakeDoubleAccessor(&UbSsd::m_latencySigmaLoadDelta),
                          MakeDoubleChecker<double>(0.0, 3.0))
            .AddAttribute("LatencySigmaLoadFrom",
                          "Units in flight per device at which the access latency starts to widen.",
                          UintegerValue(192),
                          MakeUintegerAccessor(&UbSsd::m_latencySigmaLoadFrom),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("LatencySigmaLoadTo",
                          "Units in flight per device at which the access latency has widened by "
                          "LatencySigmaLoadDelta.",
                          UintegerValue(256),
                          MakeUintegerAccessor(&UbSsd::m_latencySigmaLoadTo),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("BandwidthSigma",
                          "Sigma of the log-normal transfer time at the device bandwidth ( PCIe/"
                          "controller jitter).",
                          DoubleValue(1.0),
                          MakeDoubleAccessor(&UbSsd::m_bandwidthSigma),
                          MakeDoubleChecker<double>(0.0, 3.0))
            .AddAttribute("Bandwidth",
                          "Sequential bandwidth of one SSD (PCIe 5.0 x4 NVMe ~= 12 GB/s).",
                          DataRateValue(DataRate("11.6GB/s")),
                          MakeDataRateAccessor(&UbSsd::m_bandwidth),
                          MakeDataRateChecker())
            .AddAttribute("SsdCount",
                          "Number of SSDs behind one 1815e; a request goes to jettyNum % SsdCount.",
                          UintegerValue(5),
                          MakeUintegerAccessor(&UbSsd::m_ssdCount),
                          MakeUintegerChecker<uint32_t>(1, 1024))
            .AddAttribute("LanesPerSsd",
                          "Concurrent 4KB accesses one SSD serves before requests queue up for it "
                          "(device bandwidth x read latency / 4KB).",
                          UintegerValue(512),
                          MakeUintegerAccessor(&UbSsd::m_lanesPerSsd),
                          MakeUintegerChecker<uint32_t>(1, 4096));
    return tid;
}

UbSsd::UbSsd()
{
    NS_LOG_FUNCTION(this);
    static uint32_t instance = 0;
    m_rng = CreateObject<LogNormalRandomVariable>();
    m_rng->SetStream(7000 + instance++);
    EnsureDevices();
}

UbSsd::~UbSsd()
{
    NS_LOG_FUNCTION(this);
}

void
UbSsd::EnsureDevices()
{
    m_devices.assign(m_ssdCount, Device());
    for (Device& device : m_devices)
    {
        device.laneFree.assign(m_lanesPerSsd, Time(0));
    }
}

Time
UbSsd::DrawLatency(bool isWrite, uint32_t deviceIndex)
{
    const Time median = isWrite ? m_writeLatency : m_readLatency;
    double sigma = m_latencySigma;
    if (!isWrite && m_latencySigmaLoadTo > m_latencySigmaLoadFrom && deviceIndex < m_devices.size())
    {
        // The queue on this device widens the access-time spread.
        const double load =
            std::min(1.0, std::max(0.0, static_cast<double>(m_devices[deviceIndex].inFlight -
                                                                m_latencySigmaLoadFrom) /
                                                 (m_latencySigmaLoadTo - m_latencySigmaLoadFrom)));
        sigma += m_latencySigmaLoadDelta * load;
    }
    if (median.IsZero() || sigma <= 0.0)
    {
        return median;
    }
    m_rng->SetAttribute("Mu", DoubleValue(std::log(median.GetSeconds()) - sigma * sigma / 2));
    m_rng->SetAttribute("Sigma", DoubleValue(sigma));
    return Seconds(m_rng->GetValue());
}

Time
UbSsd::DrawTransfer(uint64_t bytes)
{
    const double mean = static_cast<double>(bytes) * 8.0 / static_cast<double>(m_bandwidth.GetBitRate());
    if (m_bandwidthSigma <= 0.0)
    {
        return Seconds(mean);
    }
    m_rng->SetAttribute("Mu", DoubleValue(std::log(mean) - m_bandwidthSigma * m_bandwidthSigma / 2));
    m_rng->SetAttribute("Sigma", DoubleValue(m_bandwidthSigma));
    return Seconds(m_rng->GetValue());
}

bool
UbSsd::PickNext(uint32_t deviceIndex, Unit& unit)
{
    Device& device = m_devices[deviceIndex];
    if (device.ioQueues.empty())
    {
        return false;
    }
    // Round robin over the IOs waiting on this device: start after the task served last.
    auto it = device.ioQueues.upper_bound(device.rr);
    for (size_t tried = 0; tried < device.ioQueues.size(); ++tried)
    {
        if (it == device.ioQueues.end())
        {
            it = device.ioQueues.begin();
        }
        if (!it->second.empty())
        {
            unit = it->second.front();
            it->second.pop_front();
            device.rr = it->first;
            if (it->second.empty())
            {
                it = device.ioQueues.erase(it);
            }
            return true;
        }
        it = device.ioQueues.erase(it);
    }
    return false;
}

void
UbSsd::ServiceNext(uint32_t deviceIndex)
{
    Device& device = m_devices[deviceIndex];
    device.service = EventId();
    Unit unit;
    if (!PickNext(deviceIndex, unit))
    {
        return;
    }
    const Time now = Simulator::Now();

    // Access stage: one of the device's lanes, the one that frees first.
    size_t lane = 0;
    for (size_t i = 1; i < device.laneFree.size(); ++i)
    {
        if (device.laneFree[i] < device.laneFree[lane])
        {
            lane = i;
        }
    }
    const Time accessStart = std::max(now, device.laneFree[lane]);
    const Time accessDone =
        accessStart + (unit.chargeLatency ? DrawLatency(unit.isWrite, deviceIndex) : Time(0));
    device.laneFree[lane] = accessDone;

    // Transfer stage: the device's bandwidth server, shared by all its lanes.
    const Time transfer = DrawTransfer(unit.bytes);
    const Time transferStart = std::max(accessDone, device.transferFree);
    const Time finish = transferStart + transfer;
    device.transferFree = finish;
    device.transferBusy += transfer;
    ++device.requests;

    Simulator::Schedule(finish - now,
                        &UbSsd::Complete,
                        this,
                        deviceIndex,
                        unit.depth,
                        unit.bytes,
                        now,
                        device.rr,
                        unit.done);
    // More units may start now on the other lanes or at the bandwidth server.
    Simulator::ScheduleNow(&UbSsd::ServiceNext, this, deviceIndex);
}

void
UbSsd::Submit(uint32_t jettyNum,
              uint64_t bytes,
              Callback<void> done,
              bool isWrite,
              bool chargeLatency)
{
    NS_LOG_FUNCTION(this << jettyNum << bytes << isWrite << chargeLatency);
    if (m_devices.size() != m_ssdCount)
    {
        EnsureDevices();
    }
    const uint32_t deviceIndex = jettyNum % m_ssdCount;
    Device& device = m_devices[deviceIndex];
    Unit unit;
    unit.bytes = bytes;
    unit.done = done;
    unit.isWrite = isWrite;
    unit.chargeLatency = chargeLatency;
    unit.depth = device.inFlight++;
    device.ioQueues[jettyNum].push_back(unit);
    ++device.requests;
    if (!device.service.IsPending())
    {
        device.service = Simulator::ScheduleNow(&UbSsd::ServiceNext, this, deviceIndex);
    }
}

void
UbSsd::Complete(uint32_t device,
                uint32_t depth,
                uint64_t bytes,
                Time submitted,
                uint32_t task,
                Callback<void> done)
{
    if (device < m_devices.size())
    {
        --m_devices[device].inFlight;
    }
    utils::UbUtils::SsdServiceNotify(m_nodeId,
                                     device,
                                     bytes,
                                     (Simulator::Now() - submitted).GetPicoSeconds(),
                                     depth,
                                     task);
    done();
}

void
UbSsd::SetNodeId(uint32_t nodeId)
{
    m_nodeId = nodeId;
}

void
UbSsd::SubmitRead(uint32_t jettyNum, uint64_t bytes, Callback<void> done, bool chargeLatency)
{
    Submit(jettyNum, bytes, done, false, chargeLatency);
}

void
UbSsd::SubmitWrite(uint32_t jettyNum, uint64_t bytes, Callback<void> done, bool chargeLatency)
{
    Submit(jettyNum, bytes, done, true, chargeLatency);
}

uint32_t
UbSsd::GetSsdCount() const
{
    return m_ssdCount;
}

uint32_t
UbSsd::GetLanesPerSsd() const
{
    return m_lanesPerSsd;
}

uint64_t
UbSsd::GetServedRequests(uint32_t device) const
{
    return device < m_devices.size() ? m_devices[device].requests : 0;
}

Time
UbSsd::GetTransferBusyTime(uint32_t device) const
{
    return device < m_devices.size() ? m_devices[device].transferBusy : Time(0);
}

void
UbSsd::DoDispose()
{
    NS_LOG_FUNCTION(this);
    m_devices.clear();
    m_rng = nullptr;
    Object::DoDispose();
}

} // namespace ns3
