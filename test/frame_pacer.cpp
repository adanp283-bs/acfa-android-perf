// Host unit and SurfaceFlinger simulation tests for FramePacer and VsyncEstimator.
#include "runtime/gpu/frame_pacer.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

using rt::gpu::android::FramePacer;
using rt::gpu::android::VsyncEstimator;

namespace {

constexpr int64_t kMs = 1'000'000;

// Models Android SurfaceFlinger latching a buffer onto the hardware VSync grid:
// a frame submitted at `submitNs` with `presentationTimeNs` (0 if unset) and
// GPU fence finishing at `submitNs + gpuLatencyNs` latches at the earliest
// hardware VSync V_k such that:
//   1. submitNs + sfCutoffNs <= V_k   (arrived before SF composition cutoff)
//   2. submitNs + gpuLatencyNs <= V_k (GPU fence signaled)
//   3. V_k >= presentationTimeNs      (EGL_ANDROID_presentation_time honored)
//   4. V_k > lastDisplayedVsyncNs     (cannot replace an already-latched VSync)
int64_t simulateSurfaceFlinger(int64_t submitNs, int64_t presentationTimeNs,
                               int64_t hwOriginNs, int64_t hwPeriodNs,
                               int64_t sfCutoffNs, int64_t gpuLatencyNs,
                               int64_t lastDisplayedVsyncNs) {
  const int64_t readyBy = std::max(submitNs + sfCutoffNs, submitNs + gpuLatencyNs);
  int64_t minVsync = std::max(readyBy, presentationTimeNs);
  int64_t v = FramePacer::snapCeil(minVsync, hwOriginNs, hwPeriodNs);
  if (lastDisplayedVsyncNs > 0 && v <= lastDisplayedVsyncNs) {
    v = lastDisplayedVsyncNs + hwPeriodNs;
  }
  return v;
}

void testGridMath() {
  assert(FramePacer::floorDiv(5, 3) == 1);
  assert(FramePacer::floorDiv(-1, 3) == -1);
  assert(FramePacer::floorDiv(-3, 3) == -1);
  assert(FramePacer::floorDiv(-4, 3) == -2);
  assert(FramePacer::ceilDiv(5, 3) == 2);
  assert(FramePacer::ceilDiv(0, 3) == 0);
  assert(FramePacer::ceilDiv(-3, 3) == -1);
  assert(FramePacer::ceilDiv(-1, 3) == 0);
  assert(FramePacer::ceilDiv(-4, 3) == -1);
  assert(FramePacer::ceilDiv(INT64_MIN, 1) == INT64_MIN);
  assert(FramePacer::ceilDiv(INT64_MIN, 3) == INT64_MIN / 3);
  assert(FramePacer::ceilDiv(INT64_MAX, 2) == INT64_MAX / 2 + 1);

  FramePacer pacer;
  assert(pacer.targetPeriodNs() == FramePacer::kTargetPeriodNs);
  assert(pacer.computeStride(33'333'333) == 1);  // 30 Hz
  assert(pacer.computeStride(16'623'500) == 2);  // 60.155 Hz (iQOO Pad Pro)
  assert(pacer.computeStride(16'666'667) == 2);  // 60 Hz
  assert(pacer.computeStride(11'111'111) == 3);  // 90 Hz
  assert(pacer.computeStride(8'333'333) == 4);   // 120 Hz
  assert(pacer.computeStride(6'944'444) == 5);   // 144 Hz
}

void testVsyncEstimator() {
  VsyncEstimator est;
  est.setNominal(16'666'667);  // nominal 60.000 Hz reported by SF
  int64_t t = 1'000'000'000LL;
  // Real hardware ticks at 16,623,500 ns (60.155 Hz), with occasional dropped callback (2x gap).
  for (int i = 0; i < 60; ++i) {
    t += (i == 25) ? 2 * 16'623'500LL : 16'623'500LL;
    est.onFrame(t);
  }
  auto info = est.snapshot(t);
  assert(info.valid);
  assert(info.anchorNs == t);
  assert(std::abs(info.periodNs - 16'623'500) < 2'000);  // converged within 2 us

  // Dynamic refresh rate switch to 120 Hz.
  est.setNominal(8'333'333);
  for (int i = 0; i < 40; ++i) {
    t += 8'333'000LL;
    est.onFrame(t);
  }
  info = est.snapshot(t);
  assert(info.valid);
  assert(std::abs(info.periodNs - 8'333'000) < 2'000);
}

void testAnchorLifetime() {
  VsyncEstimator est;
  constexpr int64_t t = 3'000 * kMs, p = 16'666'667;
  est.setNominal(p);
  assert(!est.snapshot(t).valid);
  est.onFrame(t, t + p);
  const auto first = est.snapshot(t);
  assert(first.valid && first.anchorNs == t + p && first.generation == 1);
  est.setNominal(p);
  est.setNominal(-1);
  est.onFrame(t, t + 1);
  est.onFrame(t - 1, t + 2);
  est.onFrame(0, t + 3);
  assert(est.snapshot(t).anchorNs == first.anchorNs);
  assert(est.snapshot(t).generation == first.generation);
  assert(est.snapshot(t + 2'000 * kMs).valid);
  assert(!est.snapshot(t + 2'000 * kMs + 1).valid);
  // The preferred timeline can move by an extra tick without changing the period.
  est.onFrame(t + p - 80'000, t + 3 * p);
  assert(est.snapshot(t + p).periodNs == p - 10'000);

  est.setNominal(8'333'333);
  const auto changed = est.snapshot(t);
  assert(!changed.valid && changed.anchorNs == 0 && changed.generation == first.generation + 1);
  est.onFrame(t);
  assert(est.snapshot(t).valid && est.snapshot(t).anchorNs == t);
  est.invalidate();
  const auto reset = est.snapshot(t);
  assert(!reset.valid && reset.anchorNs == 0 && reset.generation == changed.generation + 1);
}

void testSwitchDuringSleep() {
  FramePacer pacer;
  VsyncEstimator est;
  constexpr int64_t t = 1'000 * kMs, slow = 33'333'333, fast = 8'333'333;
  est.setNominal(slow);
  est.onFrame(t);
  auto plan = pacer.plan(t + kMs, true, est.snapshot(t + kMs));
  const int64_t wake = plan.sleepUntilNs;
  assert(wake > t + fast && plan.stride == 1 && plan.periodNs == slow);
  const auto old = plan;
  est.setNominal(fast);
  est.onFrame(t + fast, t + 2 * fast);
  const auto info = est.snapshot(wake);
  pacer.onWakeup(wake, info, plan);
  assert(plan.usePresentationTime && plan.stride == 4 && plan.periodNs == fast);
  assert(plan.generation == info.generation && plan.generation != old.generation);
  assert(plan.targetPresentNs == t + 3 * fast && plan.targetPresentNs < old.targetPresentNs);
  assert(plan.presentationTimeNs == plan.targetPresentNs - fast / 2);
  assert(pacer.plan(wake + kMs, true, info).targetPresentNs == plan.targetPresentNs + 4 * fast);

  // Either change alone must allow an earlier target.
  auto shifted = info;
  shifted.anchorNs -= kMs;
  ++shifted.generation;
  pacer.onWakeup(wake, shifted, plan);
  assert(plan.targetPresentNs == t + 3 * fast - kMs);
  shifted.periodNs -= 1'000;
  pacer.onWakeup(wake, shifted, plan);
  assert(plan.periodNs == shifted.periodNs && plan.targetPresentNs == shifted.anchorNs + shifted.periodNs);

  est.invalidate();
  pacer.onWakeup(wake, est.snapshot(wake), plan);
  assert(!plan.usePresentationTime);
}

void testNoJudderOnPanel(const char* label, int64_t nominalPeriodNs,
                         int64_t realHwPeriodNs, int64_t expectedStride,
                         int64_t sfCutoffNs, int frames, int64_t callbackOffset = 0, int fps = 30) {
  VsyncEstimator est;
  est.setNominal(nominalPeriodNs);
  FramePacer pacer;

  pacer.setTargetFps(fps);
  const int64_t hwOrigin = 100'000'000'000LL;
  int64_t cbNs = hwOrigin + callbackOffset;
  auto nextCallback = [&] {
    cbNs += realHwPeriodNs;
    const int64_t hwPresentNs = cbNs - callbackOffset + realHwPeriodNs;
    est.onFrame(cbNs, callbackOffset ? hwPresentNs : cbNs);
  };
  // Warm up estimator for 10 VSyncs.
  for (int i = 0; i < 10; ++i) {
    nextCallback();
  }

  int64_t now = cbNs + 3'000'000;
  int64_t lastDisplayed = 0;
  std::vector<int64_t> gaps;
  gaps.reserve(frames);

  for (int i = 0; i < frames; ++i) {
    // Variable CPU+GPU render work: 9 ms .. 16 ms.
    const int64_t renderWork = (9 + (i * 7) % 8) * kMs;
    now += renderWork;
    while (cbNs + realHwPeriodNs <= now) {
      nextCallback();
    }

    auto vsync = est.snapshot(now);
    auto plan = pacer.plan(now, /*mission=*/true, vsync);
    assert(plan.present);
    assert(plan.usePresentationTime);
    assert(plan.stride == expectedStride);
    if (callbackOffset) assert((plan.targetPresentNs - hwOrigin) % realHwPeriodNs == 0);

    if (plan.sleepUntilNs > now) {
      // Simulate +/- 2.5 ms realistic Android scheduler wakeup jitter.
      const int64_t jitter = ((i * 13) % 5000 - 1500) * 1000LL;  // -1.5 ms .. +3.5 ms
      now = std::max(now, plan.sleepUntilNs + jitter);
      while (cbNs + realHwPeriodNs <= now) {
        nextCallback();
      }
      pacer.onWakeup(now, est.snapshot(now), plan);
    }

    const int64_t gpuReady = 500'000 + (i % 4) * 200'000;  // 0.5 .. 1.1 ms
    const int64_t displayed = simulateSurfaceFlinger(
        now, plan.presentationTimeNs, hwOrigin, realHwPeriodNs, sfCutoffNs,
        gpuReady, lastDisplayed);
    if (lastDisplayed > 0) gaps.push_back(displayed - lastDisplayed);
    lastDisplayed = displayed;
  }

  const int64_t expectedGap = expectedStride * realHwPeriodNs;
  int64_t minGap = *std::min_element(gaps.begin(), gaps.end());
  int64_t maxGap = *std::max_element(gaps.begin(), gaps.end());
  int bad = 0;
  for (int64_t g : gaps) {
    if (g != expectedGap) ++bad;
  }
  std::printf("PASS %-24s frames=%d gap=%.3f ms (min=%.3f max=%.3f bad=%d)\n",
              label, frames, expectedGap / 1e6, minGap / 1e6, maxGap / 1e6, bad);
  std::fflush(stdout);
  assert(bad == 0);
}

void testStallAndSlowRenderRecovery() {
  VsyncEstimator est;
  const int64_t hwPeriod = 16'623'500;
  est.setNominal(16'666'667);
  FramePacer pacer;
  const int64_t hwOrigin = 10'000'000'000LL;
  int64_t hwTick = hwOrigin;
  for (int i = 0; i < 20; ++i) {
    hwTick += hwPeriod;
    est.onFrame(hwTick);
  }
  int64_t now = hwTick + 2 * kMs;
  int64_t lastDisplayed = 0;
  int postStallExact = 0;

  for (int i = 0; i < 120; ++i) {
    // Inject a 189 ms scene-switch hitch at frame 50 (like iqoo06extra).
    now += (i == 50) ? 189 * kMs : 12 * kMs;
    while (hwTick + hwPeriod <= now) {
      hwTick += hwPeriod;
      est.onFrame(hwTick);
    }
    auto plan = pacer.plan(now, true, est.snapshot(now));
    assert(plan.present);  // never drop a rendered mission frame
    if (plan.sleepUntilNs > now) {
      now = plan.sleepUntilNs + 800'000;
      while (hwTick + hwPeriod <= now) {
        hwTick += hwPeriod;
        est.onFrame(hwTick);
      }
      pacer.onWakeup(now, est.snapshot(now), plan);
    }
    const int64_t displayed = simulateSurfaceFlinger(
        now, plan.presentationTimeNs, hwOrigin, hwPeriod, 6 * kMs, 500'000,
        lastDisplayed);
    if (i > 51 && displayed - lastDisplayed == 2 * hwPeriod) ++postStallExact;
    lastDisplayed = displayed;
  }
  assert(postStallExact == 68);  // 100% locked immediately after stall
  std::printf("PASS stall recovery (189 ms hitch -> immediate 33.247 ms re-lock)\n");
}

void testDynamicRefreshRateSwitch() {
  VsyncEstimator est;
  FramePacer pacer;
  int64_t hwOrigin = 50'000'000'000LL;
  int64_t hwTick = hwOrigin;
  int64_t hwPeriod = 16'623'500;  // start at 60.155 Hz
  est.setNominal(16'666'667);
  for (int i = 0; i < 15; ++i) {
    hwTick += hwPeriod;
    est.onFrame(hwTick);
  }
  int64_t now = hwTick + 2 * kMs;
  int64_t lastDisplayed = 0;
  int good120 = 0;

  for (int i = 0; i < 200; ++i) {
    if (i == 100) {
      // Switch to 120 Hz mid-mission.
      hwPeriod = 8'333'333;
      hwOrigin = hwTick;
      est.setNominal(hwPeriod);
    }
    now += 11 * kMs;
    while (hwTick + hwPeriod <= now) {
      hwTick += hwPeriod;
      est.onFrame(hwTick);
    }
    auto plan = pacer.plan(now, true, est.snapshot(now));
    if (plan.sleepUntilNs > now) {
      now = plan.sleepUntilNs + 500'000;
      while (hwTick + hwPeriod <= now) {
        hwTick += hwPeriod;
        est.onFrame(hwTick);
      }
      pacer.onWakeup(now, est.snapshot(now), plan);
    }
    const int64_t displayed = simulateSurfaceFlinger(
        now, plan.presentationTimeNs, hwOrigin, hwPeriod, 4 * kMs, 500'000,
        lastDisplayed);
    if (i > 105 && displayed - lastDisplayed == 4 * hwPeriod) ++good120;
    lastDisplayed = displayed;
  }
  assert(good120 == 94);
  std::printf("PASS dynamic 60.155 Hz -> 120 Hz switch (4-VSync lock)\n");
}

void testMenuThrottling() {
  VsyncEstimator est;
  const int64_t hwPeriod = 16'623'500;
  est.setNominal(16'666'667);
  FramePacer pacer;
  int64_t hwTick = 20'000'000'000LL;
  for (int i = 0; i < 15; ++i) {
    hwTick += hwPeriod;
    est.onFrame(hwTick);
  }
  int64_t now = hwTick + 1 * kMs;
  int shown = 0;
  for (int i = 0; i < 600; ++i) {
    now += 16'666'667;  // guest 60 Hz menu flips
    while (hwTick + hwPeriod <= now) {
      hwTick += hwPeriod;
      est.onFrame(hwTick);
    }
    auto plan = pacer.plan(now, /*mission=*/false, est.snapshot(now));
    assert(plan.sleepUntilNs == 0);  // menu never blocks guest vblank
    if (plan.present) ++shown;
  }
  // 600 guest flips (~10 s) -> ~300 displayed frames.
  assert(shown >= 295 && shown <= 305);
  std::printf("PASS menu 60->30 Hz throttling (%d/600 presented, non-blocking)\n", shown);
}

void test60HzMenuAndFallback() {
  FramePacer pacer;
  pacer.setTargetFps(60);
  assert(pacer.targetPeriodNs() == FramePacer::kTargetPeriod60Ns);
  constexpr int64_t p = 16'666'667;
  for (bool hardware : {true, false}) {
    pacer.reset();
    int64_t last = 0;
    for (int i = 1; i <= 600; ++i) {
      auto plan = pacer.plan(i*p + kMs, false, {hardware, i*p, p, 1});
      assert(plan.present && !plan.sleepUntilNs && plan.usePresentationTime == hardware);
      if (hardware) {
        assert(plan.stride == 1 && (!last || plan.targetPresentNs == last + p));
        last = plan.targetPresentNs;
      }
    }
  }
  auto first = pacer.plan(1000*p, true, {});
  assert(first.present && !first.sleepUntilNs);
  assert(pacer.plan(1000*p+kMs, true, {}).sleepUntilNs == 1001*p);
  pacer.setTargetFps(30);
  assert(pacer.targetPeriodNs() == FramePacer::kTargetPeriod30Ns && pacer.computeStride(p) == 2);
  std::puts("PASS 60 FPS menu 600/600 on grid and fallback, mission fallback and 30 FPS reset");
}

void testFallbackMode() {
  FramePacer pacer;
  FramePacer::VsyncInfo none{};
  int64_t now = 1'000'000'000LL;
  const int64_t start = now;
  const int count = 1800;
  for (int i = 0; i < count; ++i) {
    now += 20 * kMs;
    auto plan = pacer.plan(now, true, none);
    assert(plan.present && !plan.usePresentationTime);
    if (plan.sleepUntilNs > now) {
      // Coarse 15.625 ms wakeup grid (matching test/pacing.py).
      const int64_t q = 15'625'000;
      now = ((plan.sleepUntilNs + q - 1) / q) * q;
      pacer.onWakeup(now, none, plan);
    }
  }
  const double fps = double(count) * 1e9 / double(now - start);
  assert(fps > 29.95 && fps < 30.05);
  std::printf("PASS fallback mode (coarse 15.625 ms grid: %.3f fps)\n", fps);
}

}  // namespace

int main() {
  testGridMath();
  testVsyncEstimator();
  testAnchorLifetime();
  testSwitchDuringSleep();
  testNoJudderOnPanel("60 Hz callback +8 ms", 16'666'667, 16'666'667, 2, 6'000'000, 2000, 8 * kMs);
  testNoJudderOnPanel("iQOO 60.155 Hz", 16'666'667, 16'623'500, 2, 5'900'000, 3000);
  testNoJudderOnPanel("Standard 60.000 Hz", 16'666'667, 16'666'667, 2, 6'000'000, 2000);
  testNoJudderOnPanel("90 Hz LTPO", 11'111'111, 11'111'111, 3, 5'000'000, 2000);
  testNoJudderOnPanel("120 Hz LTPO", 8'333'333, 8'333'333, 4, 4'500'000, 2000);
  testNoJudderOnPanel("30 Hz native", 33'333'333, 33'333'333, 1, 8'000'000, 1000);
  testNoJudderOnPanel("60 FPS iQOO 60.155 Hz", 16'666'667, 16'623'500, 1, 5'900'000, 3000, 0, 60);
  testNoJudderOnPanel("60 FPS 120 Hz", 8'333'333, 8'333'333, 2, 4'500'000, 2000, 0, 60);
  testNoJudderOnPanel("60 FPS callback +8 ms", 16'666'667, 16'666'667, 1, 6'000'000, 2000, 8*kMs, 60);
  test60HzMenuAndFallback();
  testStallAndSlowRenderRecovery();
  testDynamicRefreshRateSwitch();
  testMenuThrottling();
  testFallbackMode();
  std::puts("ALL FRAME PACER TESTS PASSED");
  return 0;
}
