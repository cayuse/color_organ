#!/usr/bin/env python3
"""Summarise a tools/playlog.sh CSV: how busy each band stayed, where the edges
went, and whether the device stayed healthy.  Usage: python3 -I tools/playlog_summary.py build/playlog_x.csv"""
import csv, sys, statistics as st

def main(path):
    rows, unreachable = [], 0
    with open(path, newline="") as fh:
        for r in csv.DictReader(fh):
            if r.get("uptime_s") in (None, "", "unreachable"):
                unreachable += 1
                continue
            rows.append(r)
    if not rows:
        print("no samples"); return
    n = len(rows)
    print(f"{path}: {n} samples ({rows[0]['time']} - {rows[-1]['time']}), {unreachable} unreachable")
    up = [int(r["uptime_s"]) for r in rows]
    reboots = sum(1 for a, b in zip(up, up[1:]) if b < a)
    frames = [int(r["frames"]) for r in rows]
    fps = (frames[-1] - frames[0]) / max(1, up[-1] - up[0]) if reboots == 0 else float("nan")
    print(f"reboots: {reboots}   fps: {fps:.1f}   loop_max_ms: {max(int(r['loop_max_ms']) for r in rows)}   "
          f"heap_min_free: {min(int(r['heap_min_free']) for r in rows)}")
    print("edges (Hz)   min    mean    max   moves>5%")
    for i in range(5):
        v = [int(r[f"e{i}"]) for r in rows]
        moves = sum(1 for a, b in zip(v, v[1:]) if a and abs(b - a) / a > 0.05)
        print(f"  e{i}      {min(v):6d} {st.mean(v):7.0f} {max(v):6d}   {moves}")
    print("band   muted%  active%(out>0.1)  mean_out  std_out  mean_sigma  state changes")
    for b in range(4):
        out = [float(r[f"b{b}_out"]) for r in rows]
        gated = [int(r[f"b{b}_gated"]) for r in rows]
        sig = [float(r[f"b{b}_sigma"]) for r in rows]
        changes = sum(1 for a, c in zip(gated, gated[1:]) if a != c)
        print(f"  b{b}   {100*sum(gated)/n:6.1f}  {100*sum(1 for o in out if o > 0.1)/n:8.1f}         "
              f"{st.mean(out):5.2f}    {st.pstdev(out):5.2f}     {st.mean(sig):6.3f}     {changes}")

    if "song" in rows[0] and any(r["song"] for r in rows):
        print("per song: samples, active% per band, muted% per band")
        songs = []
        for r in rows:
            if not songs or songs[-1][0] != r["song"]: songs.append([r["song"], []])
            songs[-1][1].append(r)
        for name, rs in songs:
            act = " ".join(f"{100*sum(1 for r in rs if float(r[f'b{b}_out']) > 0.1)/len(rs):3.0f}" for b in range(4))
            mut = " ".join(f"{100*sum(int(r[f'b{b}_gated']) for r in rs)/len(rs):3.0f}" for b in range(4))
            print(f"  {(name or '(unknown)')[:40]:40s} {len(rs):4d}  {act}   {mut}")

if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "build/playlog_session1.csv")
