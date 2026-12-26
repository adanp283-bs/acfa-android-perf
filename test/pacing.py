"""Verify FramePacer fallback and hardware VSync pacing wiring & simulation."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
surface = (root / 'src/runtime/gpu/android_surface.cpp').read_text(encoding='utf-8')
pacer = (root / 'src/runtime/gpu/frame_pacer.h').read_text(encoding='utf-8')

assert 'EGL_ANDROID_presentation_time' in surface
assert 'AChoreographer_postFrameCallback64' in surface
for symbol in (
    'AChoreographer_postVsyncCallback',
    'AChoreographerFrameCallbackData_getFrameTimeNanos',
    'AChoreographerFrameCallbackData_getFrameTimelinesLength',
    'AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex',
    'AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos',
):
    assert f'dlsym(lib, "{symbol}")' in surface and f'{symbol}(' not in surface
assert surface.count('vsyncEstimator.snapshot(nowNs)') == 2
assert 'ALOOPER_POLL_ERROR' in surface
assert 'AChoreographer_registerRefreshRateCallback' in surface
assert 'ANativeWindow_setFrameRate' in surface
assert 'eglPresentationTime(displayHandle, output' in surface
assert "kTargetPeriod30Ns = 33'333'333" in pacer
assert "kTargetPeriod60Ns = 16'666'667" in pacer
assert "kTargetPeriodNs = kTargetPeriod30Ns" in pacer
assert surface.count("pacer.setTargetFps(cfg().fps)") == 2
assert "cfg().fps >= 55 ? 60.0f : 30.0f" in surface

period = 33_333_333


def simulate_fallback(tick, render, debt=period // 2, count=1800):
    now = 0
    due = period
    result = []
    for i in range(count):
        now += render(i)
        if now < due:
            now = ((due + tick - 1) // tick) * tick
        result.append(now)
        due = max(due, now - debt) + period
    assert len(result) == count
    assert all(b - a >= period - debt for a, b in zip(result, result[1:]))
    return result


def simulate_hw_vsync(hw_period, sf_cutoff, count=1800):
    stride = max(1, (period + hw_period // 2) // hw_period)
    frame_period = stride * hw_period
    lead = min(max(hw_period, 12_000_000), frame_period // 2)
    latch_lead = min(hw_period // 2, 6_000_000)

    def snap_nearest(t):
        return ((t + hw_period // 2) // hw_period) * hw_period

    def snap_ceil(t):
        return ((t + hw_period - 1) // hw_period) * hw_period

    now = 3_000_000
    last_target = 0
    last_disp = 0
    gaps = []
    for i in range(count):
        now += 11_000_000 + (i % 5) * 1_000_000
        earliest = snap_ceil(now + latch_lead)
        if last_target == 0:
            target = snap_ceil(now + lead)
        else:
            desired = max(snap_nearest(last_target + frame_period), last_target + hw_period)
            target = earliest if desired < earliest else desired
        submit_at = target - lead
        if now < submit_at:
            now = submit_at + ((i * 17) % 3000 - 1000) * 1000
            target = max(target, snap_ceil(now + latch_lead))
        last_target = target
        pres = target - hw_period // 2
        disp = snap_ceil(max(now + sf_cutoff, pres))
        if last_disp and disp <= last_disp:
            disp = last_disp + hw_period
        if last_disp:
            gaps.append(disp - last_disp)
        last_disp = disp
    assert all(g == frame_period for g in gaps), (min(gaps), max(gaps), frame_period)
    return gaps


if __name__ == '__main__':
    for quantum in (1, 1_000_000, 15_625_000):
        output = simulate_fallback(quantum, lambda i: 20_000_000)
        fps = len(output) * 1e9 / output[-1]
        assert 29.98 < fps < 30.02, fps
        print(f'{quantum} ns fallback wakeup grid, 20 ms render: {fps:.3f} fps')
    slow = simulate_fallback(15_625_000, lambda i: 58_000_000)
    assert slow[-1] == 58_000_000 * len(slow)
    blocked = simulate_fallback(1, lambda i: 800_000_000 if i == 50 else 5_000_000)
    assert blocked[50] - blocked[49] == 800_000_000
    assert blocked[51] - blocked[50] == period - period // 2
    assert blocked[52] - blocked[51] == period
    for name, hw_p, cut in [
        ('60.155 Hz', 16_623_500, 5_900_000),
        ('60.000 Hz', 16_666_667, 6_000_000),
        ('90.000 Hz', 11_111_111, 5_000_000),
        ('120.000 Hz', 8_333_333, 4_500_000),
    ]:
        gaps = simulate_hw_vsync(hw_p, cut)
        print(f'{name} HW VSync grid: {len(gaps)} intervals, exact {gaps[0]/1e6:.3f} ms (0 judder)')
    print('PASS fallback & hardware VSync pacing checks')
