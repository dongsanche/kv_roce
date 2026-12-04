#!/usr/bin/env python3
"""Numbers for the reaction-time document, section 3.1 (queue backlog trace of the switch's
NPU-facing out ports).

usage: q_final.py <case-dir> <switch-node> <out-ports> <in-ports>

Congestion spell of one out port: a maximal interval in which its backlog (VOQ + egress) stays
>= Kmin. Window: from the start of a spell to the first PFC pause at which this out port has the
largest backlog of all out ports (one window per spell).
"""
import bisect
import csv
import statistics
import sys

C, SW = sys.argv[1], int(sys.argv[2])
OUT = [int(x) for x in sys.argv[3].split(",")]
INP = [int(x) for x in sys.argv[4].split(",")]
D = C + "/runlog"
KMIN, S60, XOFF, XON = 5120, 61440, 98304, 90112
FPS = 25e9 / 4140  # frames per second at the NPU port's line rate


def P(q):
    return 0.0 if q <= KMIN else min(1.0, 0.01 * (q - KMIN) / (204800 - KMIN))


def q(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(p * len(v)))]


def line(name, v, unit):
    print(f"{name:58s} n={len(v):5d}  min {min(v) / unit:8.2f}  p10 {q(v, .1) / unit:8.2f}  "
          f"p50 {statistics.median(v) / unit:8.2f}  p90 {q(v, .9) / unit:8.2f}  max {max(v) / unit:8.2f}")


sers = {}
for o in OUT:
    last = {}
    with open(f"{D}/QueueTrace_node_{SW}_port_{o}.csv") as f:
        for r in csv.DictReader(f):
            if r["in_port"] or not r["total_bytes"]:
                continue
            last[int(r["time_ps"])] = int(r["total_bytes"])
    ts = sorted(last)
    sers[o] = (ts, [last[t] for t in ts])


def at(o, t):
    ts, bs = sers[o]
    return bs[bisect.bisect_right(ts, t) - 1]


spells, t60, tx, busy = [], [], [], 0
for o in OUT:
    ts, bs = sers[o]
    s = None
    for i, (t, b) in enumerate(zip(ts, bs)):
        if s is None:
            if b >= KMIN:
                s = [i, None, None, b]
            continue
        s[3] = max(s[3], b)
        if s[1] is None and b >= S60:
            s[1] = t - ts[s[0]]
        if s[2] is None and b >= XOFF:
            s[2] = t - ts[s[0]]
        if b < KMIN:
            spells.append((o, s[0], i, s[3]))
            busy += t - ts[s[0]]
            if s[1] is not None:
                t60.append(s[1])
            if s[2] is not None:
                tx.append(s[2])
            s = None
ts0 = min(sers[o][0][0] for o in OUT)
ts1 = max(sers[o][0][-1] for o in OUT)

print(f"trace {ts0 / 1e6:.0f} - {ts1 / 1e6:.0f} us")
print(f"spells (backlog >= Kmin): {len(spells)}; port time with backlog >= Kmin: "
      f"{100 * busy / (len(OUT) * (ts1 - ts0)):.0f}%")
line("spell peak (KB)", [s[3] / 1024 for s in spells], 1)
print(f"spells reaching 60KB: {len(t60)} ({100 * len(t60) / len(spells):.1f}%); reaching the pause "
      f"threshold 96KB: {len(tx)} ({100 * len(tx) / len(spells):.1f}%)")
line("Kmin -> 60KB, spells that get there (us)", t60, 1e6)
line("Kmin -> 96KB, spells that get there (us)", tx, 1e6)

pauses = []
for p in INP:
    with open(f"{D}/PfcDynamicTrace_node_{SW}_port_{p}.csv") as f:
        for r in csv.DictReader(f):
            if r["action"] == "PAUSE" and r["priority"] == "1":
                pauses.append(int(r["time_ps"]))
pauses.sort()
hit, win, mean, cnps, topb = 0, [], [], [], []
seen = set()
for t in pauses:
    top = max(OUT, key=lambda o: at(o, t))
    if at(top, t) < XON:
        continue
    hit += 1
    ts, bs = sers[top]
    i = bisect.bisect_right(ts, t) - 1
    while i > 0 and bs[i - 1] >= KMIN:
        i -= 1
    if (top, i) in seen:
        continue
    seen.add((top, i))
    t0 = ts[i]
    area = marked = 0.0
    j = i
    while j < len(ts) - 1 and ts[j] < t:
        dt = min(ts[j + 1], t) - max(ts[j], t0)
        if dt > 0:
            area += bs[j] * dt
            marked += FPS * P(bs[j]) * dt * 1e-12
        j += 1
    win.append(t - t0)
    mean.append(area / (t - t0))
    cnps.append(marked)
    topb.append(at(top, t))
print(f"PAUSE on the {len(INP)} in ports: {len(pauses)}; an out port >= xon at that moment: {hit} "
      f"({100 * hit / len(pauses):.0f}%)")
line("largest out-port backlog at a pause (KB)", [b / 1024 for b in topb], 1)
line("window: spell start -> first pause (us)", win, 1e6)
line("time-weighted mean backlog in the window (KB)", mean, 1024)
line("expected CNPs in one window", cnps, 1)
print(f"windows with an expected count below 0.1: {sum(c < 0.1 for c in cnps)}, below 1: "
      f"{sum(c < 1 for c in cnps)}, below 5: {sum(c < 5 for c in cnps)}, of {len(cnps)}")
