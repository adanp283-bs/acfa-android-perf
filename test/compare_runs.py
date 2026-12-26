"""Compare a fixed set of mission flip windows. Keep the camera at spawn until collection ends."""
from pathlib import Path
import argparse
import statistics
import re

pattern=re.compile(r'perf\] mission display ([.\d]+) fps, flips/s ([.\d]+), ms/frame: FIFO idle ([.\d]+), vblank ([.\d]+), present ([.\d]+)')
def collect(path,skip,windows):
    src=path.read_text(encoding='utf-8-sig',errors='replace')
    # Never combine separate sorties or include menus.
    start=src.find('perf] mission display')
    if start<0:
        raise ValueError(f'No complete mission window in {path}')
    end=src.find('perf] menu display',start)
    windows_in_run=pattern.findall(src[start:end if end>=0 else None])
    if len(windows_in_run)<skip+windows:
        raise ValueError(f'{path.name}: {len(windows_in_run)} windows; need {skip+windows}')
    rates=list(zip(*[map(float,row) for row in windows_in_run[skip:skip+windows]]))
    # Equal flip counts lead to unequal elapsed durations. Values in the
    # logs are rounded to 2 decimals, so all derived timings are estimates.
    secs=[60.0/f for f in rates[1]]
    secs_total=sum(secs)
    shown=sum(round(t*r) for t,r in zip(secs,rates[0]))
    return (path.name,round(shown/secs_total,2),round(60*windows/secs_total,2),
            round(statistics.median(rates[0]),2),min(rates[0]),max(rates[0]),
            round(statistics.mean(rates[2]),2),round(statistics.mean(rates[3]),2),
            round(statistics.mean(rates[4]),2))

def details(path,skip,windows):
    text=path.read_text(encoding='utf-8-sig',errors='replace')
    start=text.index('perf] mission display')
    match=text[start:].split('perf] menu display',1)[0]
    cpu=re.findall(r'perf\] mission display .*?FIFO CPU ([.\d]+) ms/flip',match)
    if len(cpu)>=skip+windows:
        cpu_ms=statistics.mean(map(float,cpu[skip:skip+windows]))
        print(f'  Mean FIFO CPU per flip: {cpu_ms:.2f} ms')
    # 120 intervals per timing line. Only use complete blocks contained
    # inside the requested range, for runs that displayed all flips.
    worst=list(map(float,re.findall(r'timing\] 120 mission presents .*? worst ([.\d]+)',match)))
    fast=pattern.findall(match)[:skip+windows]
    first,last=(skip+1)//2,(skip+windows)//2
    if last>first and len(worst)>=last and all(r[0]==r[1] for r in fast):
        print(f'  Longest frame interval in timing blocks {first+1}..{last}: {max(worst[first:last]):.2f} ms')
    shaders=re.findall(r'shaders\] preloaded hits (\d+), live links (\d+), setup ([.\d]+) ms',text)
    if shaders:
        hit,links,ms=(sum(map(float,x)) for x in zip(*shaders))
        print(f'  Full log incl. menus: {int(hit)} shader hits, {int(links)} live links, {ms:.2f} ms setup')

if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('paths',type=Path,nargs='+')
    p.add_argument('--skip',type=int,default=3)
    p.add_argument('--windows',type=int,default=6)
    p.add_argument('--details',action='store_true',help='print additional timing, CPU and shader statistics')
    args=p.parse_args()
    if args.skip<0 or args.windows<1:
        p.error('skip must be nonnegative and windows must be positive')
    print(f'Skipped {args.skip*60} flips, compared the next {args.windows*60} flips.')
    print('log,display_fps,guest_flips_per_second,median_fps,min_fps,max_fps,idle_ms,vblank_ms,present_ms')
    for f in args.paths:
        print(*collect(f,args.skip,args.windows),sep=',')
        if args.details:
            details(f,args.skip,args.windows)
