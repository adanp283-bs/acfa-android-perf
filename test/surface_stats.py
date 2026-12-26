"""Summarize overlapping SurfaceFlinger --latency windows for one game layer.

Input: a UTF-8 capture with BEGIN/END around each poll and optional
'GPU busy total' readings from the device. Only completed presentations count.
Reject discontinuous windows. A missed poll can look like a severe frame stall.
"""
import re
import sys
from pathlib import Path
from statistics import mean, median


def report(path):
    records = set()
    previous = set()
    parts = path.read_text(encoding="utf-8-sig").split("BEGIN")[1:]
    if len(parts) < 2:
        raise ValueError("Need at least two polls")
    overlaps, load = [], []
    for i, part in enumerate(parts):
        if "END" not in part:
            raise ValueError(f"Truncated poll {i+1}")
        times = {int(b) for a, b, c in re.findall(
            r"(?m)^(\d+)\s+(\d+)\s+(\d+)$", part) if 0 < int(b) < 2**62}
        if not times:
            raise ValueError(f"Empty poll {i+1}")
        if not i:
            start = max(times)
        else:
            overlaps.append(len(previous & times))
        previous = times
        records.update(times)
        match = re.search(r"(?m)^GPU +(\d+) +(\d+)", part)
        if match and int(match[2]):
            pair = (int(match[1]), int(match[2]))
            # KGSL updates its counters more slowly than the frame polls.
            if not load or pair != load[-1]:
                load.append(pair)
    if not min(overlaps):
        raise ValueError(f"{overlaps.count(0)} gaps between polls. Resample more often.")
    frames = sorted(x for x in records if x >= start)
    ms = sorted((b-a) / 1e6 for a, b in zip(frames, frames[1:]))
    n = len(ms)
    if not n:
        raise ValueError("No new presentations")
    print(f"{path.name}  {len(parts)} polls, minimum overlap {min(overlaps)}")
    print(f"{n} intervals, {(frames[-1]-start)/1e9:.3f} s, {1000/mean(ms):.3f} FPS")
    print(f"median {median(ms):.3f}, P95 {ms[int(n*.95)]:.3f}, "
          f"P99 {ms[int(n*.99)]:.3f}, max {max(ms):.3f} ms")
    if load:
        busy = 100 * sum(a for a, b in load) / sum(b for a, b in load)
        print(f"GPU busy {busy:.2f}% ({len(load)} distinct consecutive readings)")


if __name__ == "__main__":
    for file in sys.argv[1:]:
        report(Path(file))
