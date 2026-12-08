#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""KV-push (per-4KB unit push + RDMA-write ack) sweep: several NPUs sharing a VL.

Generates the incast case for each scenario with gen_case.py, runs it, and reports per-VL
read latency, completed tasks and the window throughput (total bytes / makespan).

Usage:
    python3 run_ack_sweep.py --case-root /tmp/opencode/kv-ack-cases [--bin build/scratch/ns3.44-ub-quick-example]
    python3 run_ack_sweep.py --only shared-vl-two-phase
"""
import argparse
import csv
import glob
import os
import subprocess
import sys
import shutil
import time
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))

# Common KV-push settings of the current scheme (findings 0.4): PFC backpressure, the 1815e
# request queue, 16 QPs per (ASU port, priority), the credit sizes used in the experiments.
COMMON = [
    "--kv-proto", "push", "--kv-pfc-bp", "--kv-asu-queue",
    "--kv-qps-per-port", "16", "--kv-chain-credit", "4MB", "--kv-big-credit", "64MB",
    # Every NPU issues all of its requests at once (32768 per NPU with 4KBx4096, 131072 per
    # 1825): the 1825's request queue (4096 per VL by default) must hold them all or it drops
    # the rest, and a dropped request is never retried under PFC backpressure.
    "--kv-request-queue-cap", "262144",
]

SCENARIOS = {
    # name: extra generator arguments. "shared": every NPU and ASU on one VL (pri-high = pri-low);
    # "split": the ASUs on two VLs, each shared by every NPU. The phases move the same bytes per
    # (NPU, ASU port): 16 MB.
    "shared-1mb": ["--pri-high", "1", "--pri-low", "1", "--incast-phases", "1MBx16"],
    "shared-64kb": ["--pri-high", "1", "--pri-low", "1", "--incast-phases", "64KBx256"],
    "shared-4kb": ["--pri-high", "1", "--pri-low", "1", "--incast-phases", "4KBx4096"],
    "shared-mixed": ["--pri-high", "1", "--pri-low", "1", "--incast-phases", "1MBx8,64KBx128"],
    "split-1mb": ["--incast-phases", "1MBx16"],
    "split-64kb": ["--incast-phases", "64KBx256"],
    "split-mixed": ["--incast-phases", "1MBx8,64KBx128"],
    # One READ request header names a batch of 32 IOs: 32 x 72KB (2304KB), then 32 x 8KB (256KB)
    # once the big batch completed; 4 such chains concurrently per (NPU, ASU port).
    "batch32-mixed": ["--pri-high", "1", "--pri-low", "1", "--incast-phases", "2304KBx1,256KBx1",
                      "--incast-count", "4", "--kv-batch-count", "32"],
}


def run(cmd, log, env=None, timeout=None):
    # A stalled run prints progress lines forever: the log is cut at the timeout.
    with open(log, "w") as f:
        f.write("$ " + " ".join(cmd) + "\n")
        f.flush()
        try:
            return subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT, env=env,
                                    timeout=timeout).returncode
        except subprocess.TimeoutExpired:
            f.write("\nTIMEOUT after %ss\n" % timeout)
            return -1


def pct(xs, q):
    return xs[min(len(xs) - 1, int(len(xs) * q))]


def report(case_dir):
    """Per-IO-size latency from the NPUs' KvIoTrace and the window throughput over all ASU ports."""
    starts, ends, size, vl = {}, {}, {}, {}
    with open(os.path.join(case_dir, "traffic.csv")) as f:
        for row in csv.DictReader(f):
            tid = int(row["taskId"])
            size[tid] = int(row["dataSize(Byte)"])
            vl[tid] = int(row["priority"])
    for path in glob.glob(os.path.join(case_dir, "runlog", "KvIoTrace_node_*.csv")):
        with open(path) as f:
            for row in csv.DictReader(f):
                if row["event"] != "KV IO Completes":
                    continue
                tid = int(row["task_id"])
                starts[tid] = int(row["start_ps"])
                ends[tid] = int(row["time_ps"])
    done = [t for t in size if t in ends]
    if not done:
        return "no completed task"
    total = sum(size[t] for t in done)
    makespan = (max(ends.values()) - min(starts.values())) / 1e12
    gbps = total * 8 / makespan / 1e9 if makespan > 0 else 0
    by_size = defaultdict(list)
    for t in done:
        by_size[size[t]].append((ends[t] - starts[t]) / 1e6)
    parts = []
    for sz in sorted(by_size):
        xs = sorted(by_size[sz])
        parts.append(f"{sz >> 10}KB n={len(xs)} p50 {pct(xs, 0.5):.0f}us p99 {pct(xs, 0.99):.0f}us "
                     f"max {xs[-1]:.0f}us")
    return (f"{len(done)}/{len(size)} done, {gbps:.0f} Gbps window, makespan {makespan * 1e3:.2f}ms | "
            + " ; ".join(parts))


def main(argv):
    p = argparse.ArgumentParser()
    p.add_argument("--case-root", default="/tmp/opencode/kv-ack-cases")
    # Each variant is a directory holding the ub-quick-example binary and a lib/ with its
    # unified-bus library (built from one version of the model), e.g. new/ and old/.
    p.add_argument("--variant", action="append", default=None, help="NAME=DIR (repeatable)")
    p.add_argument("--only", action="append", default=None)
    p.add_argument("--asu-count", type=int, default=4)
    p.add_argument("--npu-count", type=int, default=8)
    p.add_argument("--extra", action="append", default=[], help="more gen_case.py arguments")
    p.add_argument("--keep", action="store_true", help="keep the cases and their runlogs")
    p.add_argument("--keep-runlog", action="store_true",
                   help="keep each run's runlog/ (trace files; needs --keep to keep the case)")
    p.add_argument("--timeout", type=int, default=900, help="wall-clock limit of one run, seconds")
    p.add_argument("--sim-arg", action="append", default=[],
                   help="more arguments of the simulator itself, e.g. --sim-arg=--mtp-threads=8")
    args = p.parse_args(argv)

    variants = [v.split("=", 1) for v in (args.variant or ["new=/tmp/opencode/bin/new"])]
    for _, d in variants:
        if not os.path.exists(os.path.join(d, "ns3.44-ub-quick-example")):
            sys.exit(f"simulator binary not found in {d}")
    names = args.only if args.only else list(SCENARIOS)
    os.makedirs(args.case_root, exist_ok=True)
    repo = os.path.abspath(os.path.join(HERE, "..", ".."))
    gen = [sys.executable, os.path.join(HERE, "gen_case.py"), "--asu-count", str(args.asu_count),
           "--npu-count", str(args.npu_count), "--reads-per-asu", "16", "--shuffle-seed", "1"] + \
          COMMON + args.extra
    results = defaultdict(list)
    for name in names:
        case_dir = os.path.join(args.case_root, name)
        if run(gen + ["--output-dir", case_dir] + SCENARIOS[name],
               os.path.join(args.case_root, name + ".gen.log")) != 0:
            for v, _ in variants:
                results[v].append((name, "gen_case.py failed"))
            continue
        for v, d in variants:
            env = dict(os.environ, LD_LIBRARY_PATH=os.path.join(d, "lib"))
            log = os.path.join(args.case_root, f"{name}.{v}.run.log")
            t0 = time.time()
            rc = run([os.path.join(d, "ns3.44-ub-quick-example"), "--case-path=" + case_dir]
                     + args.sim_arg, log, env, args.timeout)
            wall = time.time() - t0
            drops = ""
            with open(log) as f:
                for line in f:
                    if "Runtime packet drops" in line:
                        drops = line.split("]")[-1].strip()
            results[v].append((name, f"rc={rc} wall {wall:.0f}s {drops} | " + report(case_dir)))
            if not args.keep_runlog:
                shutil.rmtree(os.path.join(case_dir, "runlog"), ignore_errors=True)
            shutil.rmtree(os.path.join(case_dir, "output"), ignore_errors=True)
        if not args.keep:
            shutil.rmtree(case_dir, ignore_errors=True)
            os.remove(os.path.join(args.case_root, name + ".gen.log"))
    for v, _ in variants:
        print(f"== {v}")
        for name, line in results[v]:
            print(f"{name:16s} {line}")


if __name__ == "__main__":
    main(sys.argv[1:])
