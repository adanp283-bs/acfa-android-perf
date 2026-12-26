"""Summarize complete post-warmup mission windows in an exported ACFA-Perf-log.txt."""
import re
import sys
from pathlib import Path
from statistics import median

perf=re.compile(r'perf\] (mission|menu) display ([\d.]+) fps, flips/s ([\d.]+)')
cache=re.compile(r'gpu\] 60 flips: (\d+) draws, .*? (\d+)/(\d+) cached vertices, (\d+) KiB vertex upload, (\d+)/(\d+) cached indices, (\d+) KiB index upload')
slow=re.compile(r'perf\] slow mission flip ([0-9.]+) ms: FIFO CPU ([-0-9.]+), FIFO idle ([0-9.]+), vblank ([0-9.]+), present ([0-9.]+) ms, (\d+) commands, (\d+) batched words, (\d+) draws')
updates=re.compile(r'gles\] 60 flips: (\d+) UBO writes, (\d+) binds avoided, (\d+) reused short index streams, (\d+) returning textures')

def report(path):
    rates=[]
    samples=[]
    spikes=[]
    uploads=[]
    current=None
    warm=False
    pending=None
    for line in path.read_text(encoding='utf-8-sig',errors='replace').splitlines():
        if m:=slow.search(line):
            spikes.append(tuple(map(float,m.groups())))
        if m:=updates.search(line):
            current=tuple(map(int,m.groups()))
        if m:=cache.search(line):
            pending=tuple(map(int,m.groups()))
        if m:=perf.search(line):
            if m[1]=='mission' and warm:
                rates.append((float(m[2]),float(m[3])))
                # GPU and display windows do not necessarily share boundaries.
                if pending is not None:
                    samples.append(pending)
                if current is not None:
                    uploads.append(current)
            current=None
            warm=m[1]=='mission'
            pending=None
    if not rates:
        raise SystemExit('No complete mission window after warm-up. Play a mission for at least 120 flips.')
    print(f'{path.name}  {len(rates)} post-warmup 60-flip windows')
    print(f'Median mission display {median(r[0] for r in rates):.2f} fps, internal {median(r[1] for r in rates):.2f} flips/s')
    print('Mission display windows:',*[r[0] for r in rates])
    if samples:
        draws,vh,vt,vu,ih,it,iu=map(sum,zip(*samples))
        n=len(samples)
        print(f'{n} overlapping GPU windows, {draws} draws')
        for name,hit,total,kib in [('vertices',vh,vt,vu),('indices',ih,it,iu)]:
            if total:
                print(f'{name}: {hit}/{total} reused ({hit*100/total:.2f}%), {kib/n/60:.1f} KiB/flip uploaded')
    if uploads:
        writes, binds, reuse, returned=map(sum,zip(*uploads))
        n=len(uploads)*60
        print(f'{len(uploads)} GPU windows, per flip: {writes/n:.1f} uniform writes, {binds/n:.1f} uniform binds avoided, {reuse/n:.1f} repeated index uploads avoided')
        print(f'{returned} validated texture reuses after more than 45 flips out of view')
    if spikes:
        print('Longest logged mission intervals, including warmup (rate limited)')
        for period,cpu,idle,wait,present,commands,words,draws in sorted(spikes,reverse=True)[:5]:
            print(f'{period:.2f} ms, FIFO CPU {cpu:.2f}, idle {idle:.2f}, vblank {wait:.2f}, present {present:.2f}, {commands:.0f} commands, {draws:.0f} draws')
if __name__=='__main__':
    report(Path(sys.argv[1] if len(sys.argv)>1 else 'ACFA-Perf-log.txt'))
