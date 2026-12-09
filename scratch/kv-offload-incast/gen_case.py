#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate an OpenUSim KV-cache offload incast case.

Topology (parameterized):

    ASU (UB, CBFC) -> union (UB switch) -> 1825 (UB|RoCE gateway) -> RoCE switch -> NPU (PFC)

ASUs are split evenly across `union_count` unions, each union fans into one 1825 gateway,
and all gateways fan into one RoCE switch that converges on `npu_count` NPUs. The workload
is the NOF read pattern: each NPU issues URMA_READ against every ASU, so all KV payloads
flow ASU -> NPU and converge on the NPU (incast).

With `--gateway-mode TRANSPORT_TERMINATION` the 1825 becomes a transport endpoint and the
read is split into two independent DCQCN domains: gateway -> ASU on the UB/CBFC side, and
NPU -> gateway on the RoCE/PFC side.

With `--workload inference` the traffic is a per-layer GLM-4-9B prefill + decode sequence:
each layer emits COMPUTE (duration derived from per-layer FLOPs / --tflops) plus URMA_READ /
URMA_WRITE against the sharded KV cache. KV is sharded by layer across the ASUs.
`--prefix-hit-tokens H` models a prefix KV-cache hit: prefill reads the cached `H` tokens
instead of recomputing them, and only computes/writes the `P-H` suffix.

Usage:
    python3 gen_case.py --output-dir scratch/kv-offload-incast \
        --asu-count 4 --npu-count 1 --union-count 2 \
        --asu-bw 200Gbps --fabric-bw 400Gbps --kv-bytes 4MB
"""
import argparse
import csv
import json
import os
import random
import sys

DEFAULT_NETWORK_ATTRIBUTES = """default ns3::UbApp::EnableMultiPath "false"
default ns3::UbApp::RoutingType "PER_FLOW_SHORTEST_PATHS"
default ns3::UbLink::Delay "+0ns"
default ns3::UbPort::UbDataRate "{fabric_bw}"
default ns3::UbPort::UbInterframeGap "+0ns"
default ns3::UbPort::CbfcFlitLenByte "20"
default ns3::UbPort::CbfcFlitsPerCell "8"
default ns3::UbPort::CbfcRetCellGrainDataPacket "4"
default ns3::UbPort::CbfcRetCellGrainControlPacket "1"
default ns3::UbPort::CbfcInitCreditCell "6553"
# Credit return at the 1825: a port sends a credit-return control frame once a VL owes the
# union this many cells; below it the credit waits for a packet to piggyback on. The union ->
# 1825 credit is 819 cells per VL (6553 shared by 8 VLs), so with the in-flight cap (few bytes
# pushed and not yet acknowledged) a busy link can hold the whole 819 cells with the threshold
# of the repo default (1024) never reached: the union stops, the 1825 has nothing to send, and
# the run stalls (28+ ASUs to one NPU).
default ns3::UbPort::CbfcCtrlCrdRtrThldCell "{cbfc_credit_return_thld}"
default ns3::UbSwitch::FlowControl "CBFC"
default ns3::UbSwitch::VlScheduler "{vl_scheduler}"
# UB side keeps CBFC credit (lossless); the DPU grants credit to the ASU through the
# bus union, and its headroom absorbs the transient ASU initial-credit burst.
default ns3::UbDpu::UbFlowControl "CBFC"
default ns3::UbDpu::RoceFlowControl "PFC_DYNAMIC"
default ns3::UbDpu::HonorRocePfcPause "{gw_honor_pfc}"
default ns3::UbApp::KvRetransmitTimeout "{kv_rto}"
default ns3::UbApp::KvRequestTimeout "{kv_request_timeout}"
default ns3::UbApp::KvHoleTimeout "{kv_hole_timeout}"
default ns3::UbApp::KvRereadWholeTail "{kv_reread_whole_tail}"
default ns3::UbApp::KvMaxRetransmits "{kv_max_retrans}"
default ns3::UbApp::KvCnpInterval "{kv_cnp_interval}"
default ns3::UbApp::KvQpsPerPort "{kv_qps_per_port}"
default ns3::UbDpu::PullRequestQueueCap "{kv_request_queue_cap}"
default ns3::UbApp::KvBatchCount "{kv_batch_count}"
default ns3::UbApp::KvReReadEnabled "{kv_reread_enabled}"
default ns3::UbDpu::KvCnpWindow "{kv_cnp_window}"
default ns3::UbDpu::KvCnpFactor "{kv_cnp_factor}"
default ns3::UbDpu::KvGrowQuiet "{kv_grow_quiet}"
default ns3::UbDpu::KvCnpFloorWqes "{kv_cnp_floor_wqes}"
default ns3::UbDpu::KvCnpFloorUnitBytes "{kv_cnp_floor_unit}"
default ns3::UbDpu::KvPfcCreditFactor "{kv_pfc_credit_factor}"
default ns3::UbDpu::KvQpCreditCapBytes "{kv_chain_credit}"
default ns3::UbDpu::KvCreditGrowBytes "{kv_credit_grow}"
default ns3::UbController::KvBigIoThresholdBytes "{kv_big_io_threshold}"
default ns3::UbController::KvChainCreditBytes "{kv_chain_credit}"
default ns3::UbController::KvChargePerUnit "{kv_charge_per_unit}"
default ns3::UbController::KvBigCreditBytes "{kv_big_credit}"
default ns3::UbController::KvSsdReadUnitBytes "{kv_ssd_read_unit}"
default ns3::UbController::KvEgressIoBurstBytes "{kv_egress_io_burst}"
default ns3::UbController::KvChainGranularity "{kv_chain_granularity}"
default ns3::UbDpu::KvCnpSignalOnly "{kv_node_credit}"
default ns3::UbController::KvNodeCredit "{kv_node_credit}"
default ns3::UbController::KvNodeAlpha "{kv_node_alpha}"
default ns3::UbController::KvNodeBeta "{kv_node_beta}"
default ns3::UbController::KvCcMaxCreditBytes "{kv_cc_max_credit}"
default ns3::UbController::KvCcCreditBaseBytes "{kv_cc_credit_base}"
default ns3::UbController::KvNandCycle "{kv_nand_cycle}"
default ns3::UbDpu::KvCreditPerQp "{kv_credit_per_qp}"
default ns3::UbDpu::KvCreditIncast "{kv_credit_incast}"
default ns3::UbDpu::KvGlobalCreditDynamic "{kv_global_credit_dynamic}"
default ns3::UbDpu::KvLanePaceDynamic "{kv_lane_pace_dynamic}"
default ns3::UbDpu::KvEgressVlCount "{kv_egress_vl_count}"
default ns3::UbDpu::KvEgressVlMode "{kv_egress_vl_map}"
default ns3::UbDpu::KvEgressVlBase "{kv_egress_vl_base}"
default ns3::UbDpu::KvSinkCapInitBps "{kv_sink_cap_init_bps}"
default ns3::UbDpu::KvSinkCapMaxBps "{kv_sink_cap_max_bps}"
default ns3::UbDpu::KvSinkCapStepBps "{kv_sink_cap_step_bps}"
default ns3::UbDpu::KvLaneRateBps "{kv_lane_rate_bps}"
default ns3::UbDpu::KvLaneBurstBytes "{kv_lane_burst}"
default ns3::UbDpu::KvLaneShareBps "{kv_lane_share_bps}"
default ns3::UbDpu::KvCreditTime "{kv_credit_time}"
default ns3::UbController::KvQueueCheckInterval "{kv_queue_check}"
# DPU CC role: TRANSPARENT (pure forwarder, rate control lives on the ASU CTP CC) or RP
# (the DPU is the RoCE reaction point, paces its RoCE-side egress and backpressures the ASU).
default ns3::UbDpu::CcRole "{dpu_role}"
default ns3::UbDpu::GradedBackpressure "{graded_bp_enabled}"
default ns3::UbDpu::RpPushEnabled "{rp_push_enabled}"
default ns3::UbDpu::RpCqeFallbackEnabled "{rp_cqe_fallback_enabled}"
default ns3::UbTransportChannel::EnableRetrans "true"
default ns3::UbTransportChannel::BaseRTO "+25600ns"
default ns3::UbTransportChannel::MaxRetransAttempts "7"
default ns3::UbTransportChannel::RetransExponentFactor "1"
default ns3::UbTransportChannel::DefaultMaxWqeSegNum "1000"
default ns3::UbTransportChannel::DefaultMaxInflightPacketSize "1000"
default ns3::UbTransportChannel::TpOooThreshold "2048"
default ns3::UbTransportChannel::RoutingType "PER_FLOW_SHORTEST_PATHS"
default ns3::UbSwitchAllocator::AllocationTime "+10ns"
default ns3::UbQueueManager::ReservePerQueueBytes "0"
default ns3::UbQueueManager::SharedPoolBytes "{shared_pool_bytes}"
# SharedPoolBytes + HeadroomPerPortBytes are the union/1825 receive buffer. Under
# --kv-pfc-bp the 1825 hands a frame's CBFC credit back to the union only once it has
# forwarded the frame to RoCE, so a PFC-paused VL keeps its frames (up to one whole WQE
# per lane) inside this headroom: it is the union -> 1825 credit per port.
default ns3::UbQueueManager::HeadroomPerPortBytes "{headroom_bytes}"
default ns3::UbQueueManager::AlphaShift "{pfc_alpha_shift}"
default ns3::UbQueueManager::DynamicPfcResumeGapBytes "8192"
default ns3::UbHostDcqcn::CnpInterval "+50000ns"
# DCQCN LineRate/InitialRate are NOT set here: UbHostDcqcn::OnTpAttached derives them from the
# sender port's per-link data rate (topology.csv), so 1815e/NPU pace at 200G and the 1825 at 400G.
default ns3::UbHostDcqcn::RateIncreaseTimer "+55000ns"
default ns3::UbHostDcqcn::AlphaUpdateInterval "+55000ns"
default ns3::UbHostDcqcn::ByteCounterThreshold "10485760"
default ns3::UbHostDcqcn::RateAi "40Mbps"
default ns3::UbHostDcqcn::HyperAiRate "100Mbps"
default ns3::UbHostDcqcn::FastRecoveryLimit "5"
default ns3::UbHostDcqcn::AlphaGain "0.00390625"
# The RoCE switch's marking thresholds: the union switches take UB_UNION_DCQCN_* below instead.
default ns3::UbSwitchDcqcn::KminBytes "{roce_kmin}"
default ns3::UbSwitchDcqcn::KmaxBytes "{roce_kmax}"
default ns3::UbSwitchDcqcn::Pmax "0.01"

# UB transport: RTP (default) or CTP (compact, coarse per-dest-Entity/VL CNP rate control)
default ns3::UbApp::TransportMode "{transport_mode}"
default ns3::UbApp::CqeEnabled "{cqe_enabled}"
default ns3::UbCtpTransportService::CcEnabled "{ctp_cc_enabled}"
default ns3::UbCtpTransportService::CcLineRate "400Gbps"
default ns3::UbCtpTransportService::CcInitialRate "400Gbps"
default ns3::UbCtpTransportService::CcRateAi "{ctp_rate_ai}"
default ns3::UbCtpTransportService::CcHyperAiRate "100Mbps"
default ns3::UbCtpTransportService::CcRateIncreaseTimer "+55000ns"
default ns3::UbCtpTransportService::CcByteCounterThreshold "10485760"
default ns3::UbCtpTransportService::CcFastRecoveryLimit "5"
default ns3::UbCtpTransportService::CcAlphaGain "0.00390625"
default ns3::UbCtpTransportService::CcCnpInterval "{ctp_cnp_interval}"

# ASU SSD 存储模型：按 Jetty 分队列 + WRR + 延迟/带宽（PCIe 5.0 例值）
default ns3::UbSsd::ReadLatency "{ssd_read_latency}"
default ns3::UbSsd::WriteLatency "{ssd_write_latency}"
default ns3::UbSsd::Bandwidth "{ssd_bandwidth}"
default ns3::UbSsd::SsdCount "{ssd_count}"
default ns3::UbSsd::LanesPerSsd "{ssd_lanes}"
default ns3::UbSsd::LatencySigma "{ssd_latency_sigma}"
default ns3::UbSsd::BandwidthSigma "{ssd_bandwidth_sigma}"

global UB_FAULT_ENABLE "false"
global UB_PRIORITY_NUM "16"
global UB_VL_NUM "16"
global UB_CC_ALGO "DCQCN"
global UB_CC_ENABLED "{ub_cc_enabled}"
# Per-node CTP CC opt-out: listed nodes' senders ignore CNPs/external rates (CC-blind).
global UB_CC_DISABLED_NODES "{cc_disabled_nodes}"
# Union-only channelized lane map: fixed ASU-port -> gateway-egress lanes (bus union).
global UB_UNION_STATIC_INGRESS_MAP "{union_static_map}"
# Per-WQE 1825 pull: token-gated WQE starts + unbound 1815e-side CBFC credit.
global UB_PULL_MODE "{pull_mode}"
global UB_KV_PUSH_MODE "{kv_push_mode}"
global UB_KV_CC "{kv_cc}"
global UB_KV_QP_DCQCN "{kv_qp_dcqcn}"
global UB_KV_IPQCN "{kv_ipqcn}"
global UB_KV_NODE_CREDIT "{kv_node_credit}"
global UB_KV_INFLIGHT_CAP "{kv_inflight_cap}"
global UB_KV_INFLIGHT_GATE_SSD "{kv_inflight_gate_ssd}"
global UB_KV_INFLIGHT_SSD_TIME "{kv_inflight_ssd_time}"
global UB_KV_IO_FIFO "{kv_io_fifo}"
global UB_KV_ACK_CREDIT "{kv_ack_credit}"
default ns3::UbController::KvAckPortBps "{kv_ack_port_bps}"
default ns3::UbController::KvAckAlphaGrow "{kv_ack_alpha_grow}"
default ns3::UbController::KvAckAlphaTimer "{kv_ack_alpha_timer}"
default ns3::UbController::KvAckTimeout "{kv_ack_timeout}"
default ns3::UbController::KvAckGrowUtilization "{kv_ack_grow_utilization}"
default ns3::UbDpu::KvAckActiveHold "{kv_ack_active_hold}"
default ns3::UbController::KvInflightShareBps "{kv_inflight_share}"
default ns3::UbController::KvInflightMarginBytes "{kv_inflight_margin}"
default ns3::UbDpu::KvWqeReserveBytes "{kv_wqe_reserve}"
default ns3::UbDpu::KvRxBuffersBytes "{kv_rx_buffers}"
default ns3::UbController::KvSsdReadAheadUnits "{kv_read_ahead}"
default ns3::UbController::KvSsdQueueBytes "{kv_ssd_queue}"
default ns3::UbController::KvRttBaseWindow "{kv_rtt_base_window}"
default ns3::UbController::KvFlowCycle "{kv_flow_cycle}"
default ns3::UbController::KvSsdFlowCycle "{kv_ssd_flow_cycle}"
default ns3::UbController::KvIoSlotGap "{kv_io_slot_gap}"
default ns3::UbController::KvNodeCnpPeriod "{kv_node_cnp_period}"
default ns3::UbDpu::KvIpqcnCnpPeriod "{kv_ipqcn_cnp_period}"
default ns3::UbDpu::KvIpqcnAlphaGain "{kv_ipqcn_alpha_gain}"
default ns3::UbDpu::KvIpqcnLineRate "{kv_ipqcn_line_rate}"
default ns3::UbDpu::KvIpqcnInitialRate "{kv_ipqcn_initial_rate}"
default ns3::UbDpu::KvIpqcnMinRate "{kv_ipqcn_min_rate}"
default ns3::UbDpu::KvIpqcnRateAi "{kv_ipqcn_rate_ai}"
default ns3::UbDpu::KvIpqcnRateHai "{kv_ipqcn_rate_hai}"
default ns3::UbDpu::KvIpqcnTimer "{kv_ipqcn_timer}"
default ns3::UbDpu::KvIpqcnBurstBytes "{kv_ipqcn_burst}"
global UB_KV_FAST_DETECT "{kv_fast_detect}"
default ns3::UbDpu::KvNpuShareBps "{kv_npu_share}"
default ns3::UbDpu::KvRateWindow "{kv_rate_window}"
default ns3::UbDpu::KvQueueTargetBytes "{kv_queue_target}"
default ns3::UbDpu::KvRttBaseWindow "{kv_rtt_base_window}"
default ns3::UbDpu::KvNpuSignalPeriod "{kv_npu_signal_period}"
default ns3::UbDpu::KvNpuLineRate "{kv_npu_line_rate}"
global UB_KV_PFC_BP "{kv_pfc_bp}"
global UB_KV_ASU_QUEUE "{kv_asu_queue}"
global UB_KV_CTP_CC "{kv_ctp_cc}"
default ns3::UbDpu::PullMode "{pull_mode}"
# Union-only DCQCN thresholds: applied only to CBFC bus switches (the union on the UB side);
# RoCE (PFC) switches keep the ns3::UbSwitchDcqcn defaults above.
global UB_UNION_DCQCN_KMIN_BYTES "{union_kmin}"
global UB_UNION_DCQCN_KMAX_BYTES "{union_kmax}"
global UB_UNION_DCQCN_PMAX "{union_pmax}"
global UB_UNION_DCQCN_PER_VL_MARK "{union_per_vl_mark}"

global UB_TRACE_ENABLE "true"
global UB_TASK_TRACE_ENABLE "true"
global UB_PACKET_TRACE_ENABLE "false"
global UB_PORT_TRACE_ENABLE "{port_trace_enable}"
global UB_RECORD_PKT_TRACE "false"
global UB_FLOW_CONTROL_TRACE_ENABLE "{fc_trace_enable}"
global UB_SSD_TRACE_ENABLE "true"
global UB_CONGESTION_CONTROL_TRACE_ENABLE "{cc_trace_enable}"

global UB_PARSE_TRACE_ENABLE "true"
global UB_PYTHON_SCRIPT_PATH "scratch/ns-3-ub-tools/trace_analysis/parse_trace.py"
global UB_QUEUE_SAMPLE_INTERVAL_NS "0"
"""


def parse_bytes(value: str) -> int:
    value = value.strip()
    units = {"B": 1, "KB": 1024, "MB": 1024**2, "GB": 1024**3}
    for suffix, mult in sorted(units.items(), key=lambda kv: len(kv[0]), reverse=True):
        if value.upper().endswith(suffix):
            return int(float(value[: -len(suffix)]) * mult)
    return int(value)


def parse_time(value: str) -> float:
    """A time such as '73us' or '1ms', in seconds."""
    value = value.strip().lower()
    for suffix, mult in (("ms", 1e-3), ("us", 1e-6), ("ns", 1e-9)):
        if value.endswith(suffix):
            return float(value[: -len(suffix)]) * mult
    sys.exit(f"unsupported time {value!r}; use e.g. 5us")


def parse_bw_gbps(value: str) -> int:
    value = value.strip().upper()
    if value.endswith("GBPS"):
        return int(float(value[:-4]))
    if value.endswith("MBPS"):
        return 0
    sys.exit(f"unsupported bandwidth {value!r}; use e.g. 200Gbps")


# GLM-4-9B (ChatGLM) public model geometry used as the fallback inference example.
# Compute is only ever a value derived from these sizes; no algorithm is executed.
GLM_4_9B = {
    "num_layers": 40,
    "hidden_size": 4096,
    "num_attention_heads": 32,
    "num_key_value_heads": 8,  # GQA
    "head_dim": 128,
    "intermediate_size": 13696,
    "bytes_per_param": 2,  # bf16
}

MODEL_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "models")


def load_model_config(model_name):
    """Load a model geometry config from models/<name>.json."""
    if model_name.endswith(".json"):
        path = model_name if os.path.isabs(model_name) else os.path.join(MODEL_DIR, model_name)
    else:
        path = os.path.join(MODEL_DIR, model_name + ".json")
    if not os.path.exists(path):
        sys.exit(f"model config not found: {path}")
    with open(path) as f:
        return json.load(f)


def kv_bytes_per_token(model):
    """K + V for one token of one layer, in bytes."""
    return 2 * model["num_key_value_heads"] * model["head_dim"] * model["bytes_per_param"]


def ffn_active_multiplier(model):
    """Active FFN multiplier: 1 for a dense model, (top-k + shared expert) for MoE."""
    return model.get("num_experts_per_tok", 1) + model.get("shared_expert", 0)


def prefill_flops_per_layer(model, prefix_tokens, new_tokens):
    """Prefill FLOPs when `prefix_tokens` hit the cache and only `new_tokens` are computed.

    The new tokens' queries attend over the full `prefix + new` context, but only the
    new tokens' QKV/out/MLP projections are charged (the prefix K/V already exist).
    """
    h = model["hidden_size"]
    g = model["num_key_value_heads"]
    d = model["head_dim"]
    heads = model["num_attention_heads"]
    inter = model["intermediate_size"]
    m = ffn_active_multiplier(model)
    total = prefix_tokens + new_tokens
    qkv = 2 * new_tokens * h * (h + 2 * g * d)
    attn = 4 * new_tokens * total * heads * d
    out = 2 * new_tokens * h * h
    mlp = m * 6 * new_tokens * h * inter
    return qkv + attn + out + mlp


def decode_flops_per_layer(model, context_tokens):
    h = model["hidden_size"]
    g = model["num_key_value_heads"]
    d = model["head_dim"]
    heads = model["num_attention_heads"]
    inter = model["intermediate_size"]
    m = ffn_active_multiplier(model)
    qkv = 2 * h * (h + 2 * g * d)
    attn = 4 * context_tokens * heads * d
    out = 2 * h * h
    mlp = m * 6 * h * inter
    return qkv + attn + out + mlp


def flops_to_ns(flops, tflops):
    return int(flops / (tflops * 1e3))


def gen_inference_traffic(npu_ids, asu_ids, prompt_tokens, decode_steps, tflops, priority,
                          prefix_hit_tokens=0, model=None):
    """Emit per-layer prefill + decode as a strict phase chain per NPU.

    Each NPU runs one request (concurrent across NPUs). KV is sharded by layer:
    layer i lives on ASU (i % asu_count). Prefill reads any cached prefix KV, computes
    the remaining suffix, and writes the suffix KV; decode reads the layer KV, computes,
    then writes the new token KV.
    """
    if model is None:
        model = GLM_4_9B
    kv_per_token = kv_bytes_per_token(model)
    num_layers = model["num_layers"]
    asu_count = len(asu_ids)
    new_tokens = prompt_tokens - prefix_hit_tokens

    rows = []
    task_id = 0
    phase = 0

    def emit(src, dst, size, op, src_port, dst_port, dep):
        nonlocal task_id, phase
        rows.append([task_id, src, dst, size, op, priority, "0ns",
                     phase, dep, src_port, dst_port])
        task_id += 1
        phase += 1
        return str(phase - 1)

    for npu_id in npu_ids:
        prev = ""
        for layer in range(num_layers):
            asu_id = asu_ids[layer % asu_count]
            if prefix_hit_tokens > 0:
                prev = emit(npu_id, asu_id, prefix_hit_tokens * kv_per_token,
                            "URMA_READ", 0, 0, prev)
            prev = emit(npu_id, npu_id,
                        flops_to_ns(prefill_flops_per_layer(model, prefix_hit_tokens,
                                                            new_tokens), tflops),
                        "COMPUTE", "", "", prev)
            prev = emit(npu_id, asu_id, new_tokens * kv_per_token, "URMA_WRITE", 0, 0, prev)
        for step in range(decode_steps):
            context = prompt_tokens + step
            for layer in range(num_layers):
                asu_id = asu_ids[layer % asu_count]
                prev = emit(npu_id, asu_id, context * kv_per_token, "URMA_READ", 0, 0, prev)
                prev = emit(npu_id, npu_id,
                            flops_to_ns(decode_flops_per_layer(model, context), tflops),
                            "COMPUTE", "", "", prev)
                prev = emit(npu_id, asu_id, kv_per_token, "URMA_WRITE", 0, 0, prev)

    return rows


def ports_with_metrics(ports, metric):
    return " ".join(str(p) for p in ports), " ".join(str(metric) for _ in ports)



def build_spine_leaf(args):
    """Chassis of two 1825s under ASU-side leaves, NPUs under NPU-side leaves, spines between.

    A chassis holds `asus_per_chassis` ASUs with two ports each; port j of an ASU goes to
    1825 j of its chassis, so one 1825 faces `asus_per_chassis` ASU ports. The 1825s of a
    chassis connect with `gw_leaf_links` links each to the chassis' ASU-side leaf switch,
    `chassis_per_asu_leaf` chassis share one. Every leaf connects to every spine with
    `leaf_spine_links` links, and the NPUs are spread evenly over the NPU-side leaves.
    """
    per_chassis, chassis_count = args.asus_per_chassis, args.chassis_count
    spine_count, npu_leaf_count = args.spine_count, args.npu_leaf_count
    if chassis_count < 1 or per_chassis < 1:
        sys.exit("--chassis-count and --asus-per-chassis must be at least 1")
    if args.asu_count != chassis_count * per_chassis:
        sys.exit("--asu-count must equal --chassis-count x --asus-per-chassis with --topology spine-leaf")
    if chassis_count % args.chassis_per_asu_leaf:
        sys.exit("--chassis-count must be a multiple of --chassis-per-asu-leaf")
    if args.npu_count % npu_leaf_count or npu_leaf_count < 1 or spine_count < 1:
        sys.exit("--npu-count must be a multiple of --npu-leaf-count (at least 1); --spine-count >= 1")
    asu_leaf_count = chassis_count // args.chassis_per_asu_leaf
    chassis_per_leaf = args.chassis_per_asu_leaf
    gw_links, up_links = args.gw_leaf_links, args.leaf_spine_links
    asu_port_count = 2  # one port to each of the two 1825s of the ASU's chassis

    asu_ids = list(range(args.asu_count))
    gw_base = args.asu_count
    gw_ids = [gw_base + 2 * c + j for c in range(chassis_count) for j in range(asu_port_count)]
    asu_leaf_base = gw_base + 2 * chassis_count
    asu_leaf_ids = list(range(asu_leaf_base, asu_leaf_base + asu_leaf_count))
    spine_base = asu_leaf_base + asu_leaf_count
    spine_ids = list(range(spine_base, spine_base + spine_count))
    npu_leaf_base = spine_base + spine_count
    npu_leaf_ids = list(range(npu_leaf_base, npu_leaf_base + npu_leaf_count))
    npu_ids = list(range(npu_leaf_base + npu_leaf_count,
                         npu_leaf_base + npu_leaf_count + args.npu_count))
    leaf_count = asu_leaf_count + npu_leaf_count

    def gw_of(asu_id, port):
        return gw_base + 2 * (asu_id // per_chassis) + port

    def asu_leaf_of(asu_id):
        return asu_leaf_ids[(asu_id // per_chassis) // chassis_per_leaf]

    def npu_leaf_of(npu_id):
        return npu_leaf_ids[(npu_id - npu_ids[0]) * npu_leaf_count // args.npu_count]

    def asu_leaf_down_port(asu_id, port, k):
        chassis = asu_id // per_chassis
        return ((chassis % chassis_per_leaf) * asu_port_count + port) * gw_links + k

    def up_port(leaf_id, spine_idx, k):
        leaf_idx = (leaf_id - asu_leaf_base) if leaf_id < npu_leaf_base \
            else asu_leaf_count + (leaf_id - npu_leaf_base)
        down = (chassis_per_leaf * asu_port_count * gw_links if leaf_id < npu_leaf_base
                else args.npu_count // npu_leaf_count)
        return down + spine_idx * up_links + k

    asu_leaf_port_count = chassis_per_leaf * asu_port_count * gw_links + spine_count * up_links
    npu_leaf_port_count = args.npu_count // npu_leaf_count + spine_count * up_links

    node_rows = [["nodeId", "nodeType", "portNum", "allocationDelay", "forwardDelay",
                  "rocePortCount", "flowControl"]]
    for nid in asu_ids:
        node_rows.append([nid, "DEVICE", asu_port_count, "1ns", "", "", ""])
    # The ASU ports face the 1825 directly (no bus union): CBFC credit is granted by the 1825.
    for nid in gw_ids:
        node_rows.append([nid, "DPU", per_chassis + gw_links, "1ns", "", gw_links, ""])
    for nid in asu_leaf_ids:
        node_rows.append([nid, "SWITCH", asu_leaf_port_count, "1ns", "", "", "PFC_DYNAMIC"])
    for nid in spine_ids:
        node_rows.append([nid, "SWITCH", leaf_count * up_links, "1ns", "", "", "PFC_DYNAMIC"])
    for nid in npu_leaf_ids:
        node_rows.append([nid, "SWITCH", npu_leaf_port_count, "1ns", "", "", "PFC_DYNAMIC"])
    for nid in npu_ids:
        node_rows.append([nid, "DEVICE", 1, "1ns", "", "", "PFC_DYNAMIC"])

    topo_rows = [["nodeId1", "portId1", "nodeId2", "portId2", "bandwidth", "delay"]]
    for asu_id in asu_ids:
        for port in range(asu_port_count):
            topo_rows.append([asu_id, port, gw_of(asu_id, port), asu_id % per_chassis,
                              args.asu_bw, "20ns"])
    for c in range(chassis_count):
        for port in range(asu_port_count):
            for k in range(gw_links):
                gw_id = gw_base + 2 * c + port
                topo_rows.append([gw_id, per_chassis + k, asu_leaf_ids[c // chassis_per_leaf],
                                  asu_leaf_down_port(c * per_chassis, port, k), args.fabric_bw,
                                  "20ns"])
    for leaf_idx, leaf_id in enumerate(asu_leaf_ids + npu_leaf_ids):
        for s, spine_id in enumerate(spine_ids):
            for k in range(up_links):
                topo_rows.append([leaf_id, up_port(leaf_id, s, k), spine_id,
                                  leaf_idx * up_links + k, args.fabric_bw, "20ns"])
    for nidx, npu_id in enumerate(npu_ids):
        topo_rows.append([npu_leaf_of(npu_id), nidx % (args.npu_count // npu_leaf_count),
                          npu_id, 0, args.npu_bw, "20ns"])

    rt_rows = [["nodeId", "dstNodeId", "dstPortId", "outPorts", "metrics"]]
    asu_out, asu_metric = ports_with_metrics(range(asu_port_count), 4)
    for asu_id in asu_ids:
        for npu_id in npu_ids:
            rt_rows.append([asu_id, npu_id, 0, asu_out, asu_metric])
    for asu_id in asu_ids:
        for port in range(asu_port_count):
            # The 1825 answers a request on the ASU port it came from, like the RoCE switches
            # route on the ASU port to pick the 1825 behind it.
            rt_rows.append([gw_of(asu_id, port), asu_id, port, asu_id % per_chassis, 1])
    gw_out, gw_metric = ports_with_metrics(range(per_chassis, per_chassis + gw_links), 1)
    for gw_id in gw_ids:
        for npu_id in npu_ids:
            rt_rows.append([gw_id, npu_id, 0, gw_out, gw_metric])
    for asu_id in asu_ids:
        leaf_id = asu_leaf_of(asu_id)
        for port in range(asu_port_count):
            downs, down_metrics = ports_with_metrics(
                [asu_leaf_down_port(asu_id, port, k) for k in range(gw_links)], 1)
            rt_rows.append([leaf_id, asu_id, port, downs, down_metrics])
        ups = [up_port(leaf_id, s, k) for s in range(spine_count) for k in range(up_links)]
        leaf_out, leaf_metric = ports_with_metrics(ups, 1)
        for npu_id in npu_ids:
            rt_rows.append([leaf_id, npu_id, 0, leaf_out, leaf_metric])
    for leaf_id in npu_leaf_ids:
        ups = [up_port(leaf_id, s, k) for s in range(spine_count) for k in range(up_links)]
        leaf_out, leaf_metric = ports_with_metrics(ups, 1)
        for asu_id in asu_ids:
            for port in range(asu_port_count):
                rt_rows.append([leaf_id, asu_id, port, leaf_out, leaf_metric])
        for nidx, npu_id in enumerate(npu_ids):
            if npu_leaf_of(npu_id) == leaf_id:
                rt_rows.append([leaf_id, npu_id, 0,
                                nidx % (args.npu_count // npu_leaf_count), 1])
    for spine_idx, spine_id in enumerate(spine_ids):
        for asu_id in asu_ids:
            leaf_idx = asu_leaf_ids.index(asu_leaf_of(asu_id))
            spine_out, spine_metric = ports_with_metrics(
                [leaf_idx * up_links + k for k in range(up_links)], 1)
            for port in range(asu_port_count):
                rt_rows.append([spine_id, asu_id, port, spine_out, spine_metric])
        for nidx, npu_id in enumerate(npu_ids):
            leaf_idx = asu_leaf_count + npu_leaf_ids.index(npu_leaf_of(npu_id))
            spine_out, spine_metric = ports_with_metrics(
                [leaf_idx * up_links + k for k in range(up_links)], 1)
            rt_rows.append([spine_id, npu_id, 0, spine_out, spine_metric])
    for npu_id in npu_ids:
        for asu_id in asu_ids:
            for port in range(asu_port_count):
                rt_rows.append([npu_id, asu_id, port, 0, 4])
    return node_rows, topo_rows, rt_rows, asu_port_count, asu_ids, npu_ids

def main(argv):
    p = argparse.ArgumentParser()
    p.add_argument("--output-dir", required=True)
    p.add_argument("--asu-count", type=int, default=4)
    p.add_argument("--npu-count", type=int, default=8,
                   help="number of NPU servers; 8 makes the switch bandwidth 1:1, fewer oversubscribe (incast)")
    p.add_argument("--union-count", type=int, default=2)
    p.add_argument("--topology", default="single-switch", choices=["single-switch", "spine-leaf"],
                   help="single-switch (default): ASUs -> unions -> 1825s -> one RoCE switch -> "
                        "NPUs; spine-leaf: chassis of two 1825s each facing asus-per-chassis ASU "
                        "ports, the chassis under ASU-side leaves, the NPUs under NPU-side leaves, "
                        "every leaf connected to every spine")
    p.add_argument("--chassis-count", type=int, default=4,
                   help="spine-leaf: number of chassis (two 1825s and asus-per-chassis ASUs each)")
    p.add_argument("--asus-per-chassis", type=int, default=4,
                   help="spine-leaf: ASUs per chassis; each has one port to each of the two 1825s, "
                        "so it is also the number of ASU ports one 1825 faces")
    p.add_argument("--chassis-per-asu-leaf", type=int, default=1,
                   help="spine-leaf: chassis sharing one ASU-side leaf switch")
    p.add_argument("--npu-leaf-count", type=int, default=4,
                   help="spine-leaf: NPU-side leaf switches, the NPUs spread evenly over them")
    p.add_argument("--spine-count", type=int, default=4, help="spine-leaf: spine switches")
    p.add_argument("--leaf-spine-links", type=int, default=2,
                   help="spine-leaf: links between each leaf and each spine")
    p.add_argument("--gw-leaf-links", type=int, default=2,
                   help="spine-leaf: links between each 1825 and its ASU-side leaf")
    p.add_argument("--no-port-trace", action="store_true",
                   help="do not write PortTrace files (large topologies)")
    p.add_argument("--no-fc-trace", action="store_true",
                   help="do not write PfcDynamicTrace/CbfcTrace files")
    p.add_argument("--asu-bw", default="200Gbps")
    p.add_argument("--fabric-bw", default="400Gbps")
    p.add_argument("--npu-bw", default="200Gbps",
                   help="NPU NIC link bandwidth (Ethernet switch -> NPU)")
    p.add_argument("--transport-mode", default="RTP", choices=["RTP", "CTP"],
                   help="UB transport mode: RTP (reliable, DCQCN/CAQM) or CTP (compact, coarse "
                        "per-{dest Entity, VL} CNP rate control)")
    p.add_argument("--kv-bytes", default="4MB")
    p.add_argument("--reads-per-asu", type=int, default=1)
    p.add_argument("--workload", default="incast",
                   choices=["incast", "inference", "pure-incast", "multi-incast", "write"],
                   help="incast: flat NOF read storm; inference: per-layer compute + KV read/write; "
                        "pure-incast: every ASU URMA_WRITEs a chunk to one NPU concurrently; "
                        "multi-incast: NPU 0 reads every ASU (incast) while the other NPUs read only "
                        "ASU 0 (light flows that share the same priority/path, HOL victim probe)")
    p.add_argument("--model", default="glm-4-9b",
                   help="model geometry config name in models/ (e.g. glm-4-9b), read by --workload inference")
    p.add_argument("--incast-size", default="16MB",
                   help="pure-incast: bytes each ASU sends to the single NPU per port")
    p.add_argument("--prompt-tokens", type=int, default=1024,
                   help="inference prefill prompt length in tokens")
    p.add_argument("--prefix-hit-tokens", type=int, default=0,
                   help="cached prompt prefix tokens already in the KV cache; prefill reads them "
                        "from the ASU instead of recomputing (must be < --prompt-tokens)")
    p.add_argument("--decode-steps", type=int, default=4,
                   help="inference number of autoregressive decode steps")
    p.add_argument("--tflops", type=float, default=500.0,
                   help="NPU compute throughput (TFLOPS) used to turn per-layer FLOPs into a duration")
    p.add_argument("--ssd-read-latency", default="73us",
                   help="ASU SSD median read access latency per 4KB transaction (log-normal around it)")
    p.add_argument("--ssd-bandwidth-sigma", type=float, default=1.0,
                   help="sigma of the log-normal transfer time at the device bandwidth")
    p.add_argument("--ssd-write-latency", default="80us",
                   help="ASU SSD fixed write latency per transaction")
    p.add_argument("--ssd-bandwidth", default="11.6GB/s",
                   help="per-SSD sequential bandwidth (PCIe 5.0 x4 NVMe)")
    p.add_argument("--ssd-count", type=int, default=5,
                   help="number of SSDs per ASU, each with its own queue and bandwidth")
    p.add_argument("--ssd-lanes", type=int, default=512,
                   help="concurrent 4KB accesses one SSD serves before requests queue up for it")
    p.add_argument("--kv-ssd-read-unit", default="4KB",
                   help="1815e reads an IO from the SSD in units of this size and merges them "
                        "before the IO enters its VL queue")
    p.add_argument("--kv-egress-io-burst", default="2MB",
                   help="DWRR quantum per VL on the 1815e ports: one IO goes out back to back "
                        "before another VL gets the port; 0 = frame-level interleave")
    p.add_argument("--ssd-latency-sigma", type=float, default=0.36,
                   help="sigma of the log-normal SSD access latency (p99 ~ exp(2.33 sigma) x median)")
    p.add_argument("--ctp-rate-ai", default="40Mbps",
                   help="CTP congestion-control additive rate increase")
    p.add_argument("--ctp-cnp-interval", default="50000ns",
                   help="CTP CNP minimum interval per {destination Entity, VL}")
    p.add_argument("--pri-high", type=int, default=1,
                   help="VL/priority for high-priority (foreground) ASU flows")
    p.add_argument("--pri-low", type=int, default=7,
                   help="VL/priority for low-priority (background) ASU flows")
    p.add_argument("--high-asu-count", type=int, default=None,
                   help="number of ASUs treated as high priority (default: half)")
    p.add_argument("--pfc-alpha-shift", type=int, default=3,
                   help="RoCE switch PFC dynamic xoff = SharedPoolBytes >> alpha (3 = 1.5MB with "
                        "the 12MB pool; 7 = 96KB, the earlier default, pauses often with the sink "
                        "draining 96KB in 3.8us)")
    p.add_argument("--shared-pool-bytes", default="12582912",
                   help="UbQueueManager shared receive buffer for the union/1825 nodes; small "
                        "values make the 1825 backpressure propagate to the union so its egress "
                        "queue fills and it marks")
    p.add_argument("--headroom-bytes", default=None,
                   help="union/1825 per-port receive headroom; default = npu-count MiB (one "
                        "1MiB CBFC credit per NPU VL: with --kv-pfc-bp a paused VL keeps its "
                        "frames inside this headroom, 2MB drops)")
    p.add_argument("--cc-trace", action="store_true",
                   help="enable UB_CONGESTION_CONTROL_TRACE_ENABLE to emit DcqcnMarkTrace/CtpCnpTrace")
    p.add_argument("--no-cc", action="store_true",
                   help="disable active congestion control (UB_CC_ENABLED + CTP CcEnabled); "
                        "only PFC/CBFC backpressure remains")
    p.add_argument("--vl-scheduler", default="sp", choices=["sp", "dwrr"],
                   help="VL inter-scheduling at switch/DPU egress: sp (strict priority) or dwrr "
                        "(weighted round-robin)")
    p.add_argument("--dpu-role", default="transparent", choices=["transparent", "rp"],
                   help="DPU congestion-control role: transparent (pure forwarder) or rp "
                        "(RoCE reaction point that paces its RoCE egress)")
    p.add_argument("--rp-push", action="store_true",
                   help="RP actively pushes its per-flow rate back to each source ASU on every "
                        "allocation update")
    p.add_argument("--cqe", action="store_true",
                   help="send a CTP completion (CQE) from the NPU to the ASU on each URMA READ "
                        "completion, so the DPU piggybacks the per-flow rate onto it (use with "
                        "--dpu-role rp instead of --rp-push)")
    p.add_argument("--graded-backpressure", action="store_true",
                   help="scheme 3: DPU acts as a per-side CC terminus; when the union marks FECN on "
                        "ASU->NPU data from its local backlog, the DPU sends a local cut-CNP back to "
                        "the source ASU (per-hop local CC). Use with --dpu-role transparent.")
    p.add_argument("--roce-kmin", default="5120",
                   help="RoCE switch DCQCN Kmin in bytes (the PFC switch; default 5120)")
    p.add_argument("--roce-kmax", default="204800",
                   help="RoCE switch DCQCN Kmax in bytes, where the marking probability is Pmax "
                        "(default 204800)")
    p.add_argument("--union-kmin", default="5120",
                   help="union-only DCQCN Kmin in bytes (CBFC bus switches only; the RoCE switch "
                        "takes --roce-kmin). Lower to sensitize union per-NL FECN marking.")
    p.add_argument("--union-per-vl-mark", action="store_true",
                   help="the union marks a frame by its own VL's backlog only (default: the NL "
                        "of two VLs shares one marking decision, so a lightly loaded VL is "
                        "marked for its sibling VL's backlog)")
    p.add_argument("--union-kmax", default="204800",
                   help="union-only DCQCN Kmax in bytes (CBFC bus switches only; default 204800)")
    p.add_argument("--union-pmax", default="0.01",
                   help="union-only DCQCN Pmax (CBFC bus switches only; default 0.01)")
    p.add_argument("--cc-disabled-nodes", default="",
                   help="comma-separated node IDs whose CTP senders ignore CNPs (CC-blind), "
                        "e.g. '0,1,2' to keep the heavy ASUs at line rate while the victim ASU "
                        "still consumes cut-CNPs")
    p.add_argument("--union-static-map", default="",
                   help="union-only channelized lane map 'inPort:outPort,...', e.g. "
                        "'0:4,1:4,2:5,3:5' (ASU ports 0,1 fixed to gateway egress 4; 2,3 to 5). "
                        "Replaces per-flow ECMP on the bus union; empty = ECMP (default).")
    p.add_argument("--kv-proto", default="urma", choices=["urma", "push"],
                   help="request/data protocol: 'urma' = existing CTP READ transaction model; "
                        "'push' = UB-top KV-push protocol (one READ request per WQE, ASU "
                        "actively pushes data, 1825 push credits)")
    p.add_argument("--gw-honor-pfc", action="store_true",
                   help="1825 throttles a VL's RoCE egress while the RoCE switch PFC-pauses it "
                        "and restarts on the resume frame (default off: the 1825 keeps sending "
                        "at its own pace on a received pause)")
    p.add_argument("--kv-rto", default="1ms",
                   help="KV-push fallback loss detection: the rest of an incomplete task is "
                        "re-read when no data of it arrived for this long")
    p.add_argument("--kv-request-timeout", default="5ms",
                   help="KV-push fallback for a task of which nothing has been received yet "
                        "(first bytes wait in the 1825 request queue, the SSD and the fabric)")
    p.add_argument("--kv-hole-timeout", default="100us",
                   help="KV-push: grace period before a hole (a frame seen beyond the contiguous "
                        "prefix, or the WQE-done marker) is re-read")
    p.add_argument("--kv-reread-holes", action="store_true",
                   help="KV-push re-read scope: re-read one hole at a time (only up to the first "
                        "frame already received beyond the contiguous prefix) instead of the "
                        "default whole tail")
    p.add_argument("--kv-chain-granularity", default="node", choices=["node", "qp"],
                   help="1815e chains: one per requester node, or one per QP; per QP the chains "
                        "share the node's --kv-chain-credit (one IO per chain a pass)")
    p.add_argument("--kv-credit-per-qp", default="node", choices=["node", "qp"],
                   help="scheme 1: the 1825 computes one credit per QP, or one per requester node")
    p.add_argument("--kv-egress-vl-count", type=int, default=1,
                   help="1825 RoCE egress: spread the data over this many egress VLs (one queue per "
                        "(RoCE port, egress VL), refilled round-robin); 1 = the request's VL")
    p.add_argument("--kv-egress-vl-map", default="qp", choices=["qp", "npu"],
                   help="1825 RoCE egress: what picks a frame's egress VL: qp spreads every "
                        "requester's QPs over the VLs (requesters share each VL); npu gives each "
                        "group of requesters its own VL")
    p.add_argument("--kv-egress-vl-base", type=int, default=1,
                   help="1825 RoCE egress: first egress VL of the requester groups")
    p.add_argument("--kv-lane-pace-dynamic", action="store_true",
                   help="1825 RoCE egress: pace each lane to its sink's cap over the sink's lanes "
                        "with backlog here (cap halves on a PFC pause, grows back when quiet)")
    p.add_argument("--kv-sink-cap-init", default="100Gbps",
                   help="dynamic lane pacing: a sink's initial cap per gateway")
    p.add_argument("--kv-sink-cap-max", default="200Gbps",
                   help="dynamic lane pacing: a sink's cap upper bound per gateway")
    p.add_argument("--kv-sink-cap-step", default="5Gbps",
                   help="dynamic lane pacing: cap growth per 55us tick when no pause for 200us")
    p.add_argument("--kv-lane-rate", default="0",
                   help="1825 RoCE egress: pace every (port, VL) lane to this rate (sink rate / lanes "
                        "feeding it, e.g. 50Gbps); 0 = uncapped")
    p.add_argument("--kv-lane-burst", default="32KB",
                   help="1825 RoCE egress: burst size of the per-lane pacing")
    p.add_argument("--kv-global-credit-dynamic", action="store_true",
                   help="scheme 1: the 1825 sizes each 1815e's global big-IO credit from the bytes "
                        "it recently forwarded for it x --kv-credit-time")
    p.add_argument("--kv-credit-incast", action="store_true",
                   help="scheme 1: size a QP's credit from the incast (lane share / active QPs x credit "
                        "time) instead of its recent throughput")
    p.add_argument("--kv-lane-share", default="50Gbps",
                   help="scheme 1 (--kv-credit-incast): sink rate / lanes feeding it")
    p.add_argument("--kv-credit-time", default="600us",
                   help="scheme 1 (--kv-credit-incast): time of flight the credit covers")
    p.add_argument("--kv-charge-per-unit", action="store_true",
                   help="1815e request queue: an IO takes its credit one 4KB unit at a time instead "
                        "of its whole length, so the credit may be smaller than an IO (down to "
                        "nothing) and bounds each chain's unacknowledged bytes")
    p.add_argument("--kv-qp-dcqcn", action="store_true",
                   help="1825 per-QP DCQCN rate: the 1825 keeps a DCQCN rate per QP (its CNPs cut "
                        "it, the IPQCN timer and byte-counter parameters raise it) and carries it "
                        "to the 1815e on the QP's completions; the 1815e sizes that QP's chain "
                        "from it (rate x NAND cycle / 2). Turns on --kv-cc and per-QP chains. "
                        "A unit takes its chain's credit when it is handed to the SSD, so the "
                        "SSD reads a unit only while its QP's chain has room for it")
    p.add_argument("--kv-cc", action="store_true",
                   help="KV-push congestion scheme 1: the NPU echoes CNPs for FECN-marked data, "
                        "the 1825 turns them into a per-QP byte credit carried on the CQE, and "
                        "the 1815e starts a WQE only while the QP's outstanding WQEs fit in it")
    p.add_argument("--kv-ctp-cc", action="store_true",
                   help="KV-push over the UB transport's congestion control: the 1815e paces its "
                        "KV data frames per (requester, VL) with the CTP sender rate control, "
                        "and the 1825 answers a union FECN mark on KV data with a CNP to "
                        "that 1815e (one per 50us per VL) that cuts its rate on that VL. The CTP rate control itself is on "
                        "unless --no-cc. Independently of this switch the 1825 never carries a "
                        "union mark onto the RoCE side.")
    p.add_argument("--kv-ipqcn", action="store_true",
                   help="RoCE side IPQCN: the 1825 paces its RoCE egress per destination NPU "
                        "(all its QPs and VLs share one sending rate). The NPU echoes CNPs for "
                        "FECN-marked data; the 1825 cuts that NPU's rate as DCQCN does (at most "
                        "once per --kv-ipqcn-cnp-period however many CNPs) and raises it back "
                        "by timer and byte counter")
    p.add_argument("--kv-ipqcn-cnp-period", default="50us",
                   help="IPQCN: least time between two rate cuts of one destination NPU")
    p.add_argument("--kv-ipqcn-alpha-gain", type=float, default=1.0 / 256.0,
                   help="IPQCN: g of alpha = (1 - g) alpha + g after a rate cut")
    p.add_argument("--kv-ipqcn-line-rate", default="400Gbps",
                   help="IPQCN: most a destination NPU's sending rate may be")
    p.add_argument("--kv-ipqcn-initial-rate", default="400Gbps",
                   help="IPQCN: a destination NPU's sending rate until its first CNP")
    p.add_argument("--kv-ipqcn-min-rate", default="1Gbps",
                   help="IPQCN: least a destination NPU's sending rate may be cut to")
    p.add_argument("--kv-ipqcn-rate-ai", default="40Mbps",
                   help="IPQCN: target rate increase per recovery event")
    p.add_argument("--kv-ipqcn-rate-hai", default="100Mbps",
                   help="IPQCN: target rate increase per recovery event in hyper increase")
    p.add_argument("--kv-ipqcn-timer", default="55us",
                   help="IPQCN: period of the timer-driven rate increase")
    p.add_argument("--kv-ipqcn-burst", default="8KB",
                   help="IPQCN: most bytes one destination NPU's pacer sends at once")
    p.add_argument("--kv-request-queue-cap", type=int, default=4096,
                   help="1825 request queue capacity per VL: requests beyond it are dropped. "
                        "Every NPU issues all of its requests at once, so it must hold the "
                        "requests of every NPU behind the 1825")
    p.add_argument("--kv-pfc-bp", action="store_true",
                   help="PFC backpressure: a PFC pause at the 1825 stops its RoCE egress for that "
                        "VL and the doorbells of the QPs it carries; CBFC credit backpressures "
                        "1815e <-> union <-> 1825 (the union and the 1815e keep their credit)")
    p.add_argument("--kv-keep-reread", action="store_true",
                   help="keep the requester's timer-driven re-reads (off by default, like the "
                        "model default: the fabric is lossless, a stalled WQE is only held, and "
                        "a WQE without data is reported after KvRequestTimeout)")
    p.add_argument("--kv-asu-queue", action="store_true",
                   help="1815e request queue (base version): a request is read from the SSD only "
                        "against credit. A small IO (< --kv-big-io-threshold) needs its requester "
                        "node's credit and waits on the node's chain; a big IO needs that and the "
                        "global credit, waits on the node's chain and moves to the global chain "
                        "once it holds the node's credit. An IO takes its whole length from the "
                        "credit when it starts and gives it back per 4KB as its data leaves the 1815e")
    p.add_argument("--kv-big-io-threshold", default="128KB",
                   help="1815e request queue: requests of at least this size are big IOs")
    p.add_argument("--kv-big-credit", default="8MB",
                   help="1815e request queue: the global credit all big IOs of a 1815e share")
    p.add_argument("--kv-queue-check", default="10us",
                   help="1815e request queue: period of the thread that re-checks the queues")
    p.add_argument("--kv-chain-credit", default="2MB",
                   help="1815e request queue: credit each node's IOs hold at most (one chain per "
                        "requester node; per QP the chains share it)")
    p.add_argument("--kv-node-credit", action="store_true",
                   help="node credit: the 1825 only reports a QP's CNP to the 1815e, which keeps a "
                        "DCQCN rate per requester node and sizes the node's credit itself: "
                        "curcredit = rate * round trip * nand cycle / round trip / 2")
    p.add_argument("--kv-inflight-cap", action="store_true",
                   help="in-flight cap (turns on --kv-node-credit): the 1815e keeps at most "
                        "share * round trip + margin bytes pushed to a requester NPU and not yet "
                        "acknowledged, every IO per unit; no rate cut on congestion")
    p.add_argument("--kv-ack-credit", action="store_true",
                   help="in-flight cap sized by the node credit formula (turns on "
                        "--kv-inflight-cap): the 1825 sends no signal; each of its acks carries the "
                        "1815es sending to the NPU, how full the NPU's port ran and whether the way "
                        "to it is congested. The 1815e keeps 16KB + rate / 8 * NAND cycle * alpha / 2 "
                        "bytes in flight, rate = NPU port rate / 1815es, alpha halved on congestion "
                        "and doubled every --kv-ack-alpha-timer without it")
    p.add_argument("--kv-ack-port-bps", default="200Gbps",
                   help="ack credit: the NPU port rate the sending 1815es share")
    p.add_argument("--kv-ack-alpha-grow", type=float, default=2.0,
                   help="ack credit: alpha is multiplied by this every --kv-ack-alpha-timer "
                        "without congestion, up to 1 (it starts and bottoms out at 1/256)")
    p.add_argument("--kv-ack-alpha-timer", default="1ms",
                   help="ack credit: time between two growths of alpha")
    p.add_argument("--kv-ack-timeout", default="5us",
                   help="ack credit: units in flight and no ack for this long counts as congestion")
    p.add_argument("--kv-ack-active-hold", default="100us",
                   help="ack credit: a 1815e counts as sending to an NPU until this long after "
                        "its last data frame left the 1825")
    p.add_argument("--kv-ack-grow-utilization", type=int, default=15,
                   help="ack credit: alpha grows only while the NPU port ran below this many "
                        "sixteenths of its line rate (16 = always)")
    p.add_argument("--kv-inflight-share", default="50Gbps",
                   help="in-flight cap: the part of an NPU's port one 1815e may fill "
                        "(NPU rate / ASUs: 200Gbps / 4)")
    p.add_argument("--cbfc-credit-return-thld", default="",
                   help="1825 CBFC credit-return threshold in cells (default 256 with "
                        "--kv-inflight-cap, otherwise the model default 1024)")
    p.add_argument("--kv-rx-buffers", default="",
                   help="1825 KV receive buffer per VL; a request is doorbelled only while its "
                        "reservation fits (default 16MB; 2MB with --kv-inflight-cap, which "
                        "reserves about 40KB per flow instead of the whole WQE; below 1MB the "
                        "1825 admits too few requests and at 512KB the simulation stalls)")
    p.add_argument("--kv-wqe-reserve", default="",
                   help="in-flight cap: receive-buffer bytes the 1825 reserves per doorbelled WQE "
                        "instead of its whole length (default: share * the 1815e's initial round "
                        "trip 5us + margin, at least two units)")
    p.add_argument("--kv-read-ahead", type=int, default=64,
                   help="in-flight cap: SSD units of one IO the SSD queue may hold at most")
    p.add_argument("--kv-ssd-queue", default="24MB",
                   help="in-flight cap: bytes of a 1815e's IOs handed to the SSD or back but not "
                        "pushed yet at most; IOs go to the SSD round robin over requesters")
    p.add_argument("--kv-inflight-gate-ssd", action=argparse.BooleanOptionalAction, default=True,
                   help="take the in-flight credit when a unit is handed to the SSD, so the SSD "
                        "reads a unit only when its flow has room (with --kv-inflight-cap; on by "
                        "default, so nothing is read ahead); the credit then covers the SSD access "
                        "time, raise --kv-inflight-margin. --no-kv-inflight-gate-ssd: a unit is "
                        "checked for the in-flight credit when it is back from the SSD")
    p.add_argument("--kv-inflight-ssd-time", default="avg", choices=["off", "avg", "max"],
                   help="in-flight cap with the SSD read gated (the default): the 1815e times its "
                        "SSD reads and the statistic of the access time over the last base window "
                        "(avg, the default, or max) is added to the round trip that sizes the "
                        "in-flight credit")
    p.add_argument("--kv-io-fifo", action="store_true",
                   help="in-flight cap: a 1815e reads and pushes a requester's IOs from the SSD in arrival "
                        "order, the requester's in-flight credit going to its oldest waiting IO; the IOs behind the first one only read ahead while it is full. "
                        "Off: every IO of the requester takes one unit per round (with "
                        "--kv-inflight-cap and --kv-ssd-queue)")
    p.add_argument("--kv-io-slot-gap", default="0",
                   help="large IOs by slot (with --kv-inflight-cap and --kv-ssd-flow-cycle): an IO of at "
                        "least 128KB is handed to the SSD whole, at most one per slot of its flow; the "
                        "slots of the flows to one NPU are this far apart, e.g. '42us'; 0 = off")
    p.add_argument("--kv-ssd-flow-cycle", default="0",
                   help="time division of the 1815e SSD reads (with --kv-inflight-cap): one round in "
                        "which every requester NPU may hand its share x cycle bytes to the SSD in "
                        "whole 4KB units (at least one) per round of a full cycle, its QPs taking turns; the in-flight cap is "
                        "not applied at the push, e.g. '8us'; 0 = off")
    p.add_argument("--kv-flow-cycle", default="0",
                   help="time division of the 1815e egress (with --kv-inflight-cap): one round in "
                        "which every requester NPU may push its share x cycle bytes in whole 4KB "
                        "units (at least one), e.g. '8us'; "
                        "0 = off")
    p.add_argument("--kv-inflight-margin", default="24KB",
                   help="in-flight cap: bytes on the way to an NPU beyond share * round trip")
    p.add_argument("--kv-fast-detect", action="store_true",
                   help="1825 fast detection (with --kv-node-credit): the 1825 judges each requester "
                        "NPU's path itself from its sending rate, the round trip of its acknowledged "
                        "frames and the PFC pauses, and reports congestion to the 1815e before a CNP "
                        "would arrive")
    p.add_argument("--kv-npu-share", default="100Gbps",
                   help="fast detection: the part of an NPU's port one 1825 may fill")
    p.add_argument("--kv-rate-window", default="10us",
                   help="fast detection: window the bytes sent to an NPU are counted over")
    p.add_argument("--kv-queue-target", default="32KB",
                   help="fast detection: excess round trip (as bytes at the NPU's rate) that "
                        "counts as congestion")
    p.add_argument("--kv-rtt-base-window", default="1ms",
                   help="fast detection: window of the least (unloaded) round trip")
    p.add_argument("--kv-npu-signal-period", default="5us",
                   help="fast detection: least time between two congestion words of one NPU")
    p.add_argument("--kv-npu-line-rate", default="200Gbps",
                   help="fast detection: the NPU's port rate")
    p.add_argument("--kv-node-cnp-period", default=None,
                   help="node credit: least time between two rate cuts of one node; its QPs' "
                        "congestion reports within that time count as one (0 = cut on every report; "
                        "default 50us, 5us with --kv-fast-detect)")
    p.add_argument("--kv-node-alpha", type=float, default=1.0,
                   help="node credit: alpha, multiplier on curcredit")
    p.add_argument("--kv-node-beta", type=float, default=1.0,
                   help="node credit: beta; largeioth = curcredit / (beta + 1), from which an IO "
                        "takes the global big-IO credit only")
    p.add_argument("--kv-cc-max-credit", default="4MB",
                   help="node credit: read_ccmax_credit, the most curcredit may be")
    p.add_argument("--kv-cc-credit-base", default="16KB",
                   help="node credit: readcc_credit_base; a node's credit is this plus curcredit")
    p.add_argument("--kv-nand-cycle", default="73us",
                   help="node credit: readnandcycle, one read cycle of the SSD's NAND")
    p.add_argument("--kv-credit-grow", default="128KB",
                   help="scheme 1: bytes added to a QP's credit by the 1825 after --kv-grow-quiet "
                        "without a CNP, carried to the 1815e on the next RDMA completion")
    p.add_argument("--kv-cnp-window", default="400us",
                   help="scheme 1: on a QP's CNP the 1825 sets the QP's credit to what it "
                        "forwarded for that QP over this recent window (times --kv-cnp-factor, "
                        "at least --kv-cnp-floor-wqes WQEs, at most --kv-chain-credit); must cover "
                        "the SSD round trip")
    p.add_argument("--kv-cnp-factor", default="1.0",
                   help="scheme 1: multiplier on the QP's recent forwarded bytes")
    p.add_argument("--kv-cnp-floor-wqes", type=int, default=1,
                   help="scheme 1: credit after a CNP never drops below this many WQEs of the IO "
                        "the QP is pushing")
    p.add_argument("--kv-pfc-credit-factor", default="0",
                   help="scheme 1: when the RoCE side PFC-pauses one of the 1825's egress (port, "
                        "VL), every requester with credit on it keeps this share of its current "
                        "credit at once (0 = off); smaller = pressed harder than on a CNP")
    p.add_argument("--kv-cnp-floor-unit", default="0",
                   help="scheme 1: size of what one step of --kv-cnp-floor-wqes covers, bytes "
                        "(0 = one whole WQE). Set it to 4KB with --kv-charge-per-unit so a QP's "
                        "credit may be pressed down to a few 4KB units")
    p.add_argument("--kv-grow-quiet", default="50us",
                   help="scheme 1: once a QP has had no CNP for this long, its CQEs tell the "
                        "1815e to grow the QP's credit again")
    p.add_argument("--kv-batch-count", type=int, default=1,
                   help="IOs named by one READ request header (a batch); the 1815e chains and "
                        "credits each IO on its own")
    p.add_argument("--kv-qps-per-port", type=int, default=1,
                   help="QPs a requester spreads its reads to one (ASU port, priority) over, "
                        "load balanced by fewest WQEs in flight")
    p.add_argument("--kv-cnp-interval", default="50us",
                   help="scheme 1 minimum interval between the CNPs the NPU sends for one QP")
    p.add_argument("--kv-max-retrans", type=int, default=100,
                   help="KV-push: consecutive re-reads of one task without any progress before "
                        "the requester stops retrying")
    p.add_argument("--incast-phases", default="",
                   help="incast: successive IO phases of one incast as 'SIZExCOUNT,...' per "
                        "(NPU, ASU port), chained (a phase starts once the previous one "
                        "completed), e.g. '1MBx8,64KBx128' = big IOs then small IOs; "
                        "replaces --kv-bytes/--reads-per-asu")
    p.add_argument("--incast-count", type=int, default=1,
                   help="incast: number of such incasts each NPU runs concurrently")
    p.add_argument("--incast-waves", type=int, default=1,
                   help="incast with --incast-phases: number of times each incast of "
                        "--incast-count repeats its phases; wave w starts at w x "
                        "--incast-wave-gap whatever the earlier waves are doing")
    p.add_argument("--incast-wave-gap", default="",
                   help="incast: start interval between the --incast-waves waves, e.g. '200us'")
    p.add_argument("--incast-asus-per-npu", type=int, default=0,
                   help="incast with --incast-phases: each NPU reads only this many ASUs "
                        "(NPU i reads ASUs i, i+1, ...; 0 = every ASU)")
    p.add_argument("--shuffle-seed", type=int, default=None,
                   help="incast: shuffle each NPU's read order with this seed instead of "
                        "listing them grouped by ASU (KV blocks are hash-spread over the "
                        "ASUs, so a requester's outstanding reads hit every ASU at a time)")
    p.add_argument("--pull-mode", action="store_true",
                   help="per-WQE 1825 pull: the 1825 grants CTP_PULL tokens to ASUs (one WQE "
                        "per token, re-issued once the granted WQE's data fully crosses the "
                        "1825); 1815e-side CBFC credit is unbound (pull tokens bind)")
    args = p.parse_args(argv)
    if args.kv_qp_dcqcn:
        args.kv_cc = True  # the CNPs of a QP reach the 1825's per-QP state and its completions carry the word
        args.kv_chain_granularity = "qp"
        args.kv_credit_per_qp = "qp"  # the 1825 keeps one DCQCN rate per QP
        # The chain is sized from the rate (rate x NAND cycle / 2), which may be below one WQE:
        # the IOs then take it one 4KB unit at a time, as with the in-flight cap.
        args.kv_charge_per_unit = True
    if args.kv_ack_credit:
        args.kv_inflight_cap = True  # the ack credit sizes the in-flight cap; the 1825's per-flow
        # reservation stays the in-flight cap's (share * 5us + margin): it bounds how many
        # flows have a WQE at the 1825, not the bytes a flow may have on the way
    if args.kv_inflight_cap:
        args.kv_node_credit = True  # the in-flight cap sizes the node credit
        share_bps = parse_bw_gbps(args.kv_inflight_share) * 1e9
        unit = parse_bytes("4KB")
        wqe_reserve = max(2 * unit, int(share_bps * 5e-6 / 8) + parse_bytes(args.kv_inflight_margin))
        if args.kv_wqe_reserve:
            wqe_reserve = parse_bytes(args.kv_wqe_reserve)
    if not args.kv_rx_buffers:
        args.kv_rx_buffers = "2MB" if args.kv_inflight_cap else "16MB"
    if not args.cbfc_credit_return_thld:
        args.cbfc_credit_return_thld = "256" if args.kv_inflight_cap else "1024"

    asu_port_count = args.union_count  # each ASU connects to every union
    kv = parse_bytes(args.kv_bytes)
    asu_bw_gbps = parse_bw_gbps(args.asu_bw)
    fabric_bw_gbps = parse_bw_gbps(args.fabric_bw)
    gateway_port_count = (args.asu_count * asu_bw_gbps) // fabric_bw_gbps
    if args.topology != "spine-leaf" and (
            gateway_port_count < 1 or args.asu_count * asu_bw_gbps % fabric_bw_gbps != 0):
        sys.exit("asu_count * asu_bw must be a positive multiple of fabric_bw")

    high_asu_count = args.high_asu_count if args.high_asu_count is not None else args.asu_count // 2
    high_asu_count = max(0, min(high_asu_count, args.asu_count))

    def priority_for_asu(asu_idx):
        return args.pri_high if asu_idx < high_asu_count else args.pri_low

    cc_flag = "false" if args.no_cc else "true"

    os.makedirs(args.output_dir, exist_ok=True)

    # Node layout: each ASU has union_count ports (one 200G link to each union), each union
    # aggregates asu_count*asu_bw into gateway_port_count*fabric_bw (1:1), and each gateway
    # mirrors that capacity on its RoCE side into one Ethernet switch. Each NPU exposes a
    # single npu_bw (200G) NIC into that Ethernet switch -- the incast convergence point.
    asu_ids = list(range(0, args.asu_count))
    union_ids = list(range(args.asu_count, args.asu_count + args.union_count))
    gw_ids = list(range(args.asu_count + args.union_count,
                        args.asu_count + 2 * args.union_count))
    roce_switch_id = args.asu_count + 2 * args.union_count
    npu_ids = list(range(roce_switch_id + 1, roce_switch_id + 1 + args.npu_count))
    union_port_count = args.asu_count + gateway_port_count
    gw_port_count = 2 * gateway_port_count
    roce_port_count = args.union_count * gateway_port_count + args.npu_count

    # node.csv
    node_rows = [["nodeId", "nodeType", "portNum", "allocationDelay", "forwardDelay",
                  "rocePortCount", "flowControl"]]
    for nid in asu_ids:
        node_rows.append([nid, "DEVICE", asu_port_count, "1ns", "", "", ""])
    # The union is a lossless bus, not a store-and-forward switch: fixed 100 ns forwarding
    # delay, CBFC credit (lossless). It grants credit to the ASUs; the 1825 in turn grants
    # credit to the union. No extra node type is needed, only the 100 ns forwardDelay here.
    for nid in union_ids:
        node_rows.append([nid, "SWITCH", union_port_count, "1ns", "100ns", "", ""])
    for nid in gw_ids:
        node_rows.append([nid, "DPU", gw_port_count, "1ns", "", str(gateway_port_count), ""])
    node_rows.append([roce_switch_id, "SWITCH", roce_port_count, "1ns", "", "", "PFC_DYNAMIC"])
    for nid in npu_ids:
        node_rows.append([nid, "DEVICE", 1, "1ns", "", "", "PFC_DYNAMIC"])

    # topology.csv
    topo_rows = [["nodeId1", "portId1", "nodeId2", "portId2", "bandwidth", "delay"]]
    for asu_id in asu_ids:
        for uidx, union_id in enumerate(union_ids):
            topo_rows.append([asu_id, uidx, union_id, asu_id, args.asu_bw, "20ns"])
    for gidx, gw_id in enumerate(gw_ids):
        for k in range(gateway_port_count):
            topo_rows.append([union_ids[gidx], args.asu_count + k, gw_id, k,
                              args.fabric_bw, "20ns"])
            topo_rows.append([gw_id, gateway_port_count + k, roce_switch_id,
                              gidx * gateway_port_count + k, args.fabric_bw, "20ns"])
    for nidx, npu_id in enumerate(npu_ids):
        topo_rows.append([roce_switch_id, args.union_count * gateway_port_count + nidx,
                          npu_id, 0, args.npu_bw, "20ns"])

    # routing_table.csv. Each ASU port j is reachable only through union j; the ASU
    # reaches the NPU through either port (ECMP across its two unions).
    rt_rows = [["nodeId", "dstNodeId", "dstPortId", "outPorts", "metrics"]]
    asu_out, asu_metric = ports_with_metrics(range(asu_port_count), 4)
    if args.topology == "spine-leaf":
        node_rows, topo_rows, rt_rows, asu_port_count, asu_ids, npu_ids = build_spine_leaf(args)
    else:
        for asu_id in asu_ids:
            for npu_id in npu_ids:
                rt_rows.append([asu_id, npu_id, 0, asu_out, asu_metric])
        for uidx, union_id in enumerate(union_ids):
            for asu_id in asu_ids:
                rt_rows.append([union_id, asu_id, uidx, asu_id, 1])
            gw_ports = list(range(args.asu_count, args.asu_count + gateway_port_count))
            gw_out, gw_metric = ports_with_metrics(gw_ports, 2)
            for npu_id in npu_ids:
                rt_rows.append([union_id, npu_id, 0, gw_out, gw_metric])
        for gidx, gw_id in enumerate(gw_ids):
            for asu_id in asu_ids:
                rt_rows.append([gw_id, asu_id, gidx, 0, 2])
            roce_ports = list(range(gateway_port_count, 2 * gateway_port_count))
            roce_out, roce_metric = ports_with_metrics(roce_ports, 1)
            for npu_id in npu_ids:
                rt_rows.append([gw_id, npu_id, 0, roce_out, roce_metric])
        for gidx in range(args.union_count):
            for asu_id in asu_ids:
                sw_gw = list(range(gidx * gateway_port_count, (gidx + 1) * gateway_port_count))
                sw_out, sw_metric = ports_with_metrics(sw_gw, 3)
                rt_rows.append([roce_switch_id, asu_id, gidx, sw_out, sw_metric])
        for nidx, npu_id in enumerate(npu_ids):
            rt_rows.append([roce_switch_id, npu_id, 0,
                            args.union_count * gateway_port_count + nidx, 1])
        for npu_id in npu_ids:
            for asu_id in asu_ids:
                for port in range(asu_port_count):
                    rt_rows.append([npu_id, asu_id, port, 0, 4])

    # transport_channel.csv: one TP channel per (ASU port, NPU).
    tc_rows = [["nodeId1", "portId1", "tpn1", "nodeId2", "portId2", "tpn2",
                "priority", "metric"]]
    for npu_idx, npu_id in enumerate(npu_ids):
        for asu_idx, asu_id in enumerate(asu_ids):
            pri = priority_for_asu(asu_idx)
            for port in range(asu_port_count):
                tc_rows.append([asu_id, port, npu_idx * asu_port_count + port, npu_id, 0,
                                asu_idx * asu_port_count + port, pri, 4])

    # traffic.csv: NOF read, each NPU reads every ASU on each of its ports.
    tf_rows = [["taskId", "sourceNode", "destNode", "dataSize(Byte)", "opType",
                "priority", "delay", "phaseId", "dependOnPhases", "srcPortId", "dstPortId"]]
    if args.workload == "inference":
        if not (0 <= args.prefix_hit_tokens < args.prompt_tokens):
            sys.exit("--prefix-hit-tokens must satisfy 0 <= prefix < prompt-tokens")
        model = load_model_config(args.model)
        tf_rows.extend(gen_inference_traffic(
            npu_ids, asu_ids, args.prompt_tokens, args.decode_steps, args.tflops,
            args.pri_high, args.prefix_hit_tokens, model))
    elif args.workload == "pure-incast":
        if len(npu_ids) != 1:
            sys.exit("--workload pure-incast requires --npu-count 1 (single sink)")
        size = parse_bytes(args.incast_size)
        task_id = 0
        for asu_id in asu_ids:
            for port in range(asu_port_count):
                tf_rows.append([task_id, asu_id, npu_ids[0], size, "URMA_WRITE",
                                args.pri_high, "10ns", 0, "", port, 0])
                task_id += 1
    elif args.workload == "multi-incast":
        if len(npu_ids) < 2:
            sys.exit("--workload multi-incast requires --npu-count >= 2")
        task_id = 0
        # NPU0 (incast) reads the high-ASU-index group (0..high_asu_count-1); NPU1
        # (victim) reads the first low-index ASU. Victim/incast are split by ASU index so they
        # can share one VL (pri_high == pri_low) and still be distinct flows.
        for npu_idx, npu_id in enumerate(npu_ids):
            if npu_idx == 0:
                targets = [(asu_ids[asu_idx], priority_for_asu(asu_idx))
                           for asu_idx in range(high_asu_count)]
            else:
                targets = [(asu_ids[high_asu_count], priority_for_asu(high_asu_count))]
            for asu_id, pri in targets:
                for port in range(asu_port_count):
                    for _ in range(args.reads_per_asu):
                        tf_rows.append([task_id, npu_id, asu_id, kv, "URMA_READ",
                                        pri, "10ns", 0, "", 0, port])
                        task_id += 1
    elif args.workload == "write":
        # Write path: NPU -> ASU. Data flows NPU -> switch -> 1825 -> union -> ASU,
        # the reverse of the read direction. Congestion lands on the ASU SSD.
        task_id = 0
        for npu_id in npu_ids:
            for asu_id in asu_ids:
                for port in range(asu_port_count):
                    for _ in range(args.reads_per_asu):
                        tf_rows.append([task_id, npu_id, asu_id, kv, "URMA_WRITE",
                                        args.pri_high, "10ns", 0, "", 0, port])
                        task_id += 1
    else:
        task_id = 0
        # --incast-phases: one incast is successive IO phases (big IOs, then small IOs once
        # the big ones completed); --incast-count such incasts run concurrently per NPU.
        phases = []
        if args.incast_phases:
            for spec in args.incast_phases.split(","):
                size, count = spec.lower().split("x")
                phases.append((parse_bytes(size), int(count)))
        wave_gap_ns = parse_time(args.incast_wave_gap) * 1e9 if args.incast_wave_gap else 0.0
        if args.incast_waves < 1:
            sys.exit("--incast-waves must be at least 1")
        if args.incast_waves > 1 and not wave_gap_ns:
            sys.exit("--incast-waves > 1 needs --incast-wave-gap")
        if not 0 <= args.incast_asus_per_npu <= len(asu_ids):
            sys.exit("--incast-asus-per-npu must be between 0 and the ASU count")
        asus_per_npu = args.incast_asus_per_npu or len(asu_ids)
        # NPU i reads ASUs i, i+1, ...; without --incast-asus-per-npu the order stays 0, 1, ...
        asus_of = [[(npu_idx + j) % len(asu_ids) if args.incast_asus_per_npu else j
                    for j in range(asus_per_npu)]
                   for npu_idx in range(len(npu_ids))]
        for npu_idx, npu_id in enumerate(npu_ids):
            # With fewer ASUs than NPUs' share the ASUs of a NPU follow from the NPU's own index,
            # so every ASU serves as many NPUs.
            for asu_idx in asus_of[npu_idx]:
                asu_id = asu_ids[asu_idx]
                pri = priority_for_asu(asu_idx)
                for port in range(asu_port_count):
                    if not phases:
                        for _ in range(args.reads_per_asu):
                            tf_rows.append([task_id, npu_id, asu_id, kv, "URMA_READ", pri, "10ns",
                                            0, "", 0, port])
                            task_id += 1
                        continue
                    for k in range(args.incast_count):
                     for w in range(args.incast_waves):
                      for i, (size, count) in enumerate(phases):
                        # One wave = the phases once; a wave's first phase has no dependency
                        # and starts at w x gap, the later ones follow the previous phase.
                        phase_id = 1 + ((npu_idx * args.incast_count + k) * args.incast_waves
                                        + w) * len(phases) + i
                        dep = "" if i == 0 else str(phase_id - 1)
                        delay = "10ns" if w == 0 else f"{int(w * wave_gap_ns) + 10}ns"
                        for _ in range(count):
                            tf_rows.append([task_id, npu_id, asu_id, size, "URMA_READ", pri,
                                            delay, phase_id, dep, 0, port])
                            task_id += 1

    if args.shuffle_seed is not None and args.workload == "incast":
        # Grouped by ASU, the first reads of every NPU all target ASU 0: a bounded per-VL
        # request queue then engages the ASUs one after another instead of together.
        rng = random.Random(args.shuffle_seed)
        header, body = tf_rows[0], tf_rows[1:]
        shuffled = []
        for npu_id in npu_ids:
            own = [row for row in body if row[1] == npu_id]
            rng.shuffle(own)
            shuffled.extend(own)
        for task_id, row in enumerate(shuffled):
            row[0] = task_id
        tf_rows = [header] + shuffled

    def write_rows(name, rows):
        with open(os.path.join(args.output_dir, name), "w", newline="") as f:
            w = csv.writer(f)
            for r in rows:
                w.writerow([str(c) for c in r])

    write_rows("node.csv", node_rows)
    write_rows("topology.csv", topo_rows)
    write_rows("routing_table.csv", rt_rows)
    write_rows("transport_channel.csv", tc_rows)
    write_rows("traffic.csv", tf_rows)

    with open(os.path.join(args.output_dir, "network_attribute.txt"), "w") as f:
        f.write(DEFAULT_NETWORK_ATTRIBUTES.format(fabric_bw=args.fabric_bw,
                                                  transport_mode=args.transport_mode,
                                                  cqe_enabled="true" if args.cqe else "false",
                                                  vl_scheduler=args.vl_scheduler.upper(),
                                                  dpu_role="TRANSPARENT" if args.dpu_role == "transparent" else "RP",
                                                  graded_bp_enabled="true" if args.graded_backpressure else "false",
                                                  rp_push_enabled="true" if args.rp_push else "false",
                                                  rp_cqe_fallback_enabled="true" if args.cqe else "false",
                                                  ctp_rate_ai=args.ctp_rate_ai,
                                                  ctp_cnp_interval=args.ctp_cnp_interval,
                                                  ctp_cc_enabled=cc_flag,
                                                  ub_cc_enabled=cc_flag,
                                                  cc_disabled_nodes=args.cc_disabled_nodes,
                                                  union_static_map=args.union_static_map,
                                                  pull_mode="true" if args.pull_mode else "false",
                                                  kv_push_mode="true" if args.kv_proto == "push" else "false",
                                                  gw_honor_pfc="true" if args.gw_honor_pfc else "false",
                                                  kv_rto=args.kv_rto,
                                                  kv_request_timeout=args.kv_request_timeout,
                                                  kv_hole_timeout=args.kv_hole_timeout,
                                                  kv_reread_whole_tail="false" if args.kv_reread_holes else "true",
                                                  kv_max_retrans=args.kv_max_retrans,
                                                  kv_request_queue_cap=args.kv_request_queue_cap,
                                                  kv_cc="true" if args.kv_cc else "false",
                                                  kv_qp_dcqcn="true" if args.kv_qp_dcqcn else "false",
                                                  kv_ipqcn="true" if args.kv_ipqcn else "false",
                                                  kv_ctp_cc="true" if args.kv_ctp_cc else "false",
                                                  kv_ipqcn_cnp_period=args.kv_ipqcn_cnp_period,
                                                  kv_ipqcn_alpha_gain=args.kv_ipqcn_alpha_gain,
                                                  kv_ipqcn_line_rate=args.kv_ipqcn_line_rate,
                                                  kv_ipqcn_initial_rate=args.kv_ipqcn_initial_rate,
                                                  kv_ipqcn_min_rate=args.kv_ipqcn_min_rate,
                                                  kv_ipqcn_rate_ai=args.kv_ipqcn_rate_ai,
                                                  kv_ipqcn_rate_hai=args.kv_ipqcn_rate_hai,
                                                  kv_ipqcn_timer=args.kv_ipqcn_timer,
                                                  kv_ipqcn_burst=parse_bytes(args.kv_ipqcn_burst),
                                                  kv_fast_detect="true" if args.kv_fast_detect else "false",
                                                  kv_npu_share=args.kv_npu_share,
                                                  kv_rate_window=args.kv_rate_window,
                                                  kv_queue_target=parse_bytes(args.kv_queue_target),
                                                  kv_rtt_base_window=args.kv_rtt_base_window,
                                                  kv_npu_signal_period=args.kv_npu_signal_period,
                                                  kv_npu_line_rate=args.kv_npu_line_rate,
                                                  kv_pfc_bp="true" if args.kv_pfc_bp else "false",
                                                  kv_asu_queue="true" if (args.kv_asu_queue or args.kv_cc) else "false",
                                                  kv_cnp_window=args.kv_cnp_window,
                                                  kv_cnp_factor=args.kv_cnp_factor,
                                                  kv_grow_quiet=args.kv_grow_quiet,
                                                  kv_cnp_floor_wqes=args.kv_cnp_floor_wqes,
                                                  kv_cnp_floor_unit=parse_bytes(args.kv_cnp_floor_unit),
                                                  kv_pfc_credit_factor=args.kv_pfc_credit_factor,
                                                  kv_big_io_threshold=parse_bytes(args.kv_big_io_threshold),
                                                  kv_chain_credit=parse_bytes(args.kv_chain_credit),
                                                  kv_charge_per_unit="true" if args.kv_charge_per_unit else "false",
                                                  kv_big_credit=parse_bytes(args.kv_big_credit),
                                                  kv_credit_grow=parse_bytes(args.kv_credit_grow),
                                                  kv_node_credit="true" if args.kv_node_credit else "false",
                                                  kv_inflight_cap="true" if args.kv_inflight_cap else "false",
                                                  kv_inflight_gate_ssd="true" if args.kv_inflight_gate_ssd else "false",
                                                  kv_inflight_ssd_time=args.kv_inflight_ssd_time,
                                                  kv_io_fifo="true" if args.kv_io_fifo else "false",
                                                  kv_ack_credit="true" if args.kv_ack_credit else "false",
                                                  kv_ack_port_bps=args.kv_ack_port_bps,
                                                  kv_ack_alpha_grow=args.kv_ack_alpha_grow,
                                                  kv_ack_alpha_timer=args.kv_ack_alpha_timer,
                                                  kv_ack_timeout=args.kv_ack_timeout,
                                                  kv_ack_grow_utilization=args.kv_ack_grow_utilization,
                                                  kv_ack_active_hold=args.kv_ack_active_hold,
                                                  kv_flow_cycle=args.kv_flow_cycle,
                                                  kv_ssd_flow_cycle=args.kv_ssd_flow_cycle,
                                                  kv_io_slot_gap=args.kv_io_slot_gap,
                                                  kv_inflight_share=args.kv_inflight_share,
                                                  kv_inflight_margin=parse_bytes(args.kv_inflight_margin),
                                                  kv_wqe_reserve=(wqe_reserve if args.kv_inflight_cap
                                                                  else 0),
                                                  kv_rx_buffers=parse_bytes(args.kv_rx_buffers),
                                                  cbfc_credit_return_thld=args.cbfc_credit_return_thld,
                                                  kv_read_ahead=(args.kv_read_ahead if args.kv_inflight_cap
                                                                 else 0),
                                                  kv_ssd_queue=(parse_bytes(args.kv_ssd_queue)
                                                                if args.kv_inflight_cap else 0),
                                                  kv_node_alpha=args.kv_node_alpha,
                                                  kv_node_beta=args.kv_node_beta,
                                                  kv_node_cnp_period=args.kv_node_cnp_period or
                                                  ("5us" if args.kv_fast_detect else "50us"),
                                                  kv_cc_max_credit=parse_bytes(args.kv_cc_max_credit),
                                                  kv_cc_credit_base=parse_bytes(args.kv_cc_credit_base),
                                                  kv_nand_cycle=args.kv_nand_cycle,
                                                  kv_ssd_read_unit=parse_bytes(args.kv_ssd_read_unit),
                                                  kv_egress_io_burst=parse_bytes(args.kv_egress_io_burst),
                                                  kv_chain_granularity=args.kv_chain_granularity.upper(),
                                                  kv_credit_per_qp="true" if args.kv_credit_per_qp == "qp" else "false",
                                                  kv_credit_incast="true" if args.kv_credit_incast else "false",
                                                  kv_global_credit_dynamic="true" if args.kv_global_credit_dynamic else "false",
                                                  kv_lane_pace_dynamic="true" if args.kv_lane_pace_dynamic else "false",
                                                  kv_egress_vl_count=args.kv_egress_vl_count,
                                                  kv_egress_vl_map=args.kv_egress_vl_map.upper(),
                                                  kv_egress_vl_base=args.kv_egress_vl_base,
                                                  kv_sink_cap_init_bps=parse_bw_gbps(args.kv_sink_cap_init) * 10**9,
                                                  kv_sink_cap_max_bps=parse_bw_gbps(args.kv_sink_cap_max) * 10**9,
                                                  kv_sink_cap_step_bps=parse_bw_gbps(args.kv_sink_cap_step) * 10**9,
                                                  kv_lane_rate_bps=(parse_bw_gbps(args.kv_lane_rate) * 10**9) if args.kv_lane_rate != "0" else 0,
                                                  kv_lane_burst=parse_bytes(args.kv_lane_burst),
                                                  kv_lane_share_bps=parse_bw_gbps(args.kv_lane_share) * 10**9,
                                                  kv_credit_time=args.kv_credit_time,
                                                  kv_queue_check=args.kv_queue_check,
                                                  kv_cnp_interval=args.kv_cnp_interval,
                                                  kv_qps_per_port=args.kv_qps_per_port,
                                                  kv_batch_count=args.kv_batch_count,
                                                  kv_reread_enabled="true" if args.kv_keep_reread else "false",
                                                  ssd_read_latency=args.ssd_read_latency,
                                                  ssd_write_latency=args.ssd_write_latency,
                                                  ssd_bandwidth=args.ssd_bandwidth,
                                                  ssd_count=args.ssd_count,
                                                  ssd_lanes=args.ssd_lanes,
                                                  ssd_latency_sigma=args.ssd_latency_sigma,
                                                  ssd_bandwidth_sigma=args.ssd_bandwidth_sigma,
                                                   shared_pool_bytes=args.shared_pool_bytes,
                                                   pfc_alpha_shift=args.pfc_alpha_shift,
                                                   headroom_bytes=(parse_bytes(args.headroom_bytes) if args.headroom_bytes
                                                                   else args.npu_count * 1048576),
                                                  roce_kmin=args.roce_kmin,
                                                  roce_kmax=args.roce_kmax,
                                                  union_kmin=args.union_kmin,
                                                  union_kmax=args.union_kmax,
                                                  union_per_vl_mark="true" if args.union_per_vl_mark else "false",
                                                  union_pmax=args.union_pmax,
                                                  cc_trace_enable="true" if args.cc_trace else "false",
                                                  port_trace_enable=("false" if args.no_port_trace
                                                                     else "true"),
                                                  fc_trace_enable=("false" if args.no_fc_trace
                                                                   else "true")))
    if args.topology == "spine-leaf":
        print(f"Generated case in {args.output_dir}: {args.asu_count} ASU, "
              f"{args.chassis_count} chassis x 2 DPU, {args.chassis_count // args.chassis_per_asu_leaf}"
              f" ASU-side leaves, {args.spine_count} spines, {args.npu_leaf_count} NPU-side "
              f"leaves, {args.npu_count} NPU ({args.workload})")
    else:
        print(f"Generated case in {args.output_dir}: {args.asu_count} ASU, "
              f"{args.union_count} union, {args.union_count} DPU, {args.npu_count} NPU "
              f"({args.workload})")


if __name__ == "__main__":
    main(sys.argv[1:])
