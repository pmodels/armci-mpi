#!/usr/bin/env python3
"""Analyse the traces written by ARMCI_ACC_TRACE=1 (see PERFORMANCE.md).

usage: acc_analyze.py <prefix>      reads <prefix>.<rank> for every rank

Each trace record is 40 bytes: t0, t1 (CLOCK_MONOTONIC seconds around the MPI call),
the target's window slice base, the target's allocation base, bytes, target, kind.
Reports the cost of the accumulate calls and how much of the time a target sees
two or more accumulates in flight at once, to different allocations or to the same one.
Note: a window is one MPI_Win with one slice per process, so "windows" below are
(target, slice base) pairs, i.e. slices of windows, not windows.
"""
import struct, sys, glob, collections
pre = sys.argv[1]
S = struct.Struct('<ddQQIhh')
ev = []
for f in glob.glob(pre + '.*'):
    rank = int(f.rsplit('.', 1)[1]); b = open(f, 'rb').read()
    for t0, t1, win, alloc, nb, tgt, kind in S.iter_unpack(b[:len(b)//S.size*S.size]):
        ev.append((t0, t1, win, alloc, nb, tgt, rank))
if not ev: sys.exit("no events")
T0 = min(e[0] for e in ev)
n = len(ev); dur = [e[1]-e[0] for e in ev]
print(f"events {n}  span {max(e[1] for e in ev)-T0:.1f}s  total time in MPI_Accumulate calls {sum(dur):.2f}s (sum over ranks)")
ds = sorted(dur); q = lambda p: ds[int(p*(n-1))]*1e6
print(f"call time us: mean {sum(dur)/n*1e6:.1f} p50 {q(.5):.1f} p90 {q(.9):.1f} p99 {q(.99):.1f} max {ds[-1]*1e6:.0f}")
wins = {(e[5], e[2]) for e in ev}; allocs = {(e[5], e[3]) for e in ev}
print(f"distinct (target,window) {len(wins)}  distinct (target,allocation) {len(allocs)}  -> allocations per window {len(allocs)/max(1,len(wins)):.1f}")
# bytes by allocation across targets: rank allocations by order of first use
first = {}
for e in sorted(ev): first.setdefault(e[3] , e[0])
# concurrency per target: sweep
by_t = collections.defaultdict(list)
for e in ev: by_t[e[5]].append(e)
tot_busy = same = diff = 0.0; maxc = 0; hist = collections.Counter()
for tgt, L in by_t.items():
    pts = []
    for e in L: pts += [(e[0], 1, e[3], e[6]), (e[1], -1, e[3], e[6])]
    pts.sort(key=lambda p: (p[0], p[1]))
    act = collections.Counter(); procs = collections.Counter(); last = pts[0][0]
    for t, d, a, r in pts:
        k = sum(act.values())
        if k > 0:
            dt = t - last; tot_busy += dt
            hist[min(k, 8)] += dt
            if k >= 2:
                if len([x for x in act if act[x] > 0]) >= 2: diff += dt
                else: same += dt
        last = t
        act[a] += d
        if act[a] == 0: del act[a]
        maxc = max(maxc, sum(act.values()))
print(f"per-target busy time {tot_busy:.2f}s: with >=2 concurrent accumulates on DIFFERENT allocations {diff:.2f}s, only the SAME allocation {same:.2f}s, max concurrent {maxc}")
print("busy time by number of concurrent accumulates at a target:", {k: round(v, 2) for k, v in sorted(hist.items())})
# who is the hot target
tt = collections.Counter(e[5] for e in ev); print("accumulates by target (top):", tt.most_common(4))
