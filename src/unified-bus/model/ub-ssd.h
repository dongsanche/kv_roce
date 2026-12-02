// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_SSD_H
#define UB_SSD_H

#include "ns3/callback.h"
#include "ns3/data-rate.h"
#include "ns3/nstime.h"
#include "ns3/object.h"
#include "ns3/random-variable-stream.h"
#include "ns3/type-id.h"

#include <cstdint>
#include <deque>
#include <map>
#include <vector>

namespace ns3
{

/**
 * @brief ASU 侧 SSD 存储模型。
 *
 * 每个 1815e 挂 SsdCount 块盘，请求按 jettyNum 落到一块盘；每块盘有 LanesPerSsd 条并行通道
 * 承担访问延迟（每个 4KB 请求抽一个对数正态分布的随机延迟，中位数 ReadLatency），再用盘自己的
 * 带宽服务器（Bandwidth）串行传出数据。两个阶段都会排队：设备利用率越高，尾部延迟越大。
 * 小 IO 受通道数/延迟限制，大 IO 受带宽限制。
 */
class UbSsd : public Object
{
  public:
    static TypeId GetTypeId();
    UbSsd();
    ~UbSsd() override;

    /**
     * 提交一个读事务：jettyNum 决定落到哪块盘，bytes 决定传输时间。SSD 服务完
     * （chargeLatency ? 随机访问延迟 : 0，然后 bytes/bandwidth）后触发 done。
     * chargeLatency 让一次读的固定延迟只按事务收一次。
     */
    void SubmitRead(uint32_t jettyNum, uint64_t bytes, Callback<void> done, bool chargeLatency = true);
    /**
     * 提交一个写事务；访问延迟用 write latency。
     */
    void SubmitWrite(uint32_t jettyNum,
                     uint64_t bytes,
                     Callback<void> done,
                     bool chargeLatency = true);

    void SetNodeId(uint32_t nodeId);
    uint32_t GetSsdCount() const;
    uint32_t GetLanesPerSsd() const;
    /** 盘 device 已完成的请求数。 */
    uint64_t GetServedRequests(uint32_t device) const;
    /** 盘 device 累计的传输忙时（利用率 = 忙时 / 运行时长）。 */
    Time GetTransferBusyTime(uint32_t device) const;

  protected:
    void DoDispose() override;

  private:
    // One IO's units wait together; the device serves its IOs round robin, so the 256 units
    // of a big IO never queue ahead of a small IO's single unit.
    struct Unit
    {
        uint64_t bytes{0};
        Callback<void> done;
        bool isWrite{false};
        bool chargeLatency{true};
        uint32_t depth{0};
    };
    struct Device
    {
        std::map<uint32_t, std::deque<Unit>> ioQueues; // task -> its units waiting for a lane
        uint32_t rr{0};                                // task the round robin served last
        std::vector<Time> laneFree; // 每条通道何时空闲
        Time transferFree{0};       // 带宽服务器何时空闲
        uint64_t requests{0};
        Time transferBusy{0};
        uint32_t inFlight{0};
        EventId service;
    };

    void Submit(uint32_t jettyNum,
                uint64_t bytes,
                Callback<void> done,
                bool isWrite,
                bool chargeLatency);
    Time DrawLatency(bool isWrite, uint32_t deviceIndex);
    Time DrawTransfer(uint64_t bytes);
    void EnsureDevices();
    void ServiceNext(uint32_t deviceIndex);
    bool PickNext(uint32_t deviceIndex, Unit& unit);
    void Complete(uint32_t device, uint32_t depth, uint64_t bytes, Time submitted, uint32_t task, Callback<void> done);

    Time m_readLatency{MicroSeconds(73)};
    Time m_writeLatency{MicroSeconds(80)};
    double m_latencySigma{0.36};
    // The access-time spread widens with the device's queue: sigma rises by LatencySigmaLoadDelta
    // while the units in flight go from LatencySigmaLoadFrom to LatencySigmaLoadTo.
    double m_latencySigmaLoadDelta{0.04};
    uint32_t m_latencySigmaLoadFrom{192};
    uint32_t m_latencySigmaLoadTo{256};
    DataRate m_bandwidth{DataRate("11.6GB/s")};
    double m_bandwidthSigma{1.0}; // log-normal spread of the transfer time (controller/PCIe jitter)
    uint32_t m_ssdCount{5};
    uint32_t m_lanesPerSsd{512};
    std::vector<Device> m_devices;
    uint32_t m_nodeId{0};
    Ptr<LogNormalRandomVariable> m_rng;
};

} // namespace ns3

#endif // UB_SSD_H
