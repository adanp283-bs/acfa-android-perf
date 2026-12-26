#pragma once

#include <algorithm>
#include <cstdint>

namespace rt::gpu::android {

// Pure nanosecond frame-pacing state machine (CLOCK_MONOTONIC domain).
// Keeps mission pacing locked to the real hardware VSync grid so minor
// panel refresh-rate offsets (e.g. 60.155 Hz vs 60.000 Hz) never drift across
// SurfaceFlinger's latch cutoff and trigger 16.6/49.9 ms 3:1 judder.
class FramePacer {
 public:
  static constexpr int64_t kTargetPeriod30Ns = 33'333'333;
  static constexpr int64_t kTargetPeriod60Ns = 16'666'667;
  static constexpr int64_t kTargetPeriodNs = kTargetPeriod30Ns;
  static constexpr int64_t kMinPeriodNs = 4'000'000;      // 250 Hz
  static constexpr int64_t kMaxPeriodNs = 50'000'000;     // 20 Hz

  struct VsyncInfo {
    bool valid = false;
    int64_t anchorNs = 0;  // latest hardware VSync timestamp (CLOCK_MONOTONIC)
    int64_t periodNs = 0;  // measured hardware VSync period (ns)
    uint64_t generation = 0;
  };

  struct Plan {
    bool present = true;             // false: skip early menu/video flip
    bool usePresentationTime = false;
    int64_t sleepUntilNs = 0;        // 0: do not sleep before submitting
    int64_t presentationTimeNs = 0;  // passed to eglPresentationTimeANDROID
    int64_t targetPresentNs = 0;     // targeted hardware VSync timestamp
    int64_t stride = 0;              // VSync ticks per frame (e.g. 2 at 60 Hz)
    int64_t periodNs = 0;
    uint64_t generation = 0;
  };

  void setTargetFps(int fps) {
    const auto period = fps >= 55 ? kTargetPeriod60Ns : kTargetPeriod30Ns;
    if (targetPeriodNs_ != period) {
      targetPeriodNs_ = period;
      reset();
    }
  }
  int64_t targetPeriodNs() const { return targetPeriodNs_; }

  void reset() {
    lastTargetPresentNs_ = 0;
    fallbackNextFlipNs_ = 0;
    hasMode_ = false;
    lastMission_ = false;
  }

  // Exact integer floor division for arbitrary signed numerator and positive d.
  static int64_t floorDiv(int64_t n, int64_t d) {
    int64_t q = n / d;
    int64_t r = n % d;
    if (r < 0) --q;
    return q;
  }

  static int64_t ceilDiv(int64_t n, int64_t d) {
    const int64_t q = n / d;
    const int64_t r = n % d;
    return q + (r > 0 ? 1 : 0);
  }

  static int64_t snapNearest(int64_t t, int64_t anchor, int64_t period) {
    const int64_t k = floorDiv(t - anchor + period / 2, period);
    return anchor + k * period;
  }

  static int64_t snapCeil(int64_t t, int64_t anchor, int64_t period) {
    const int64_t k = ceilDiv(t - anchor, period);
    return anchor + k * period;
  }

  int64_t computeStride(int64_t periodNs) const {
    return std::max<int64_t>(1, (targetPeriodNs_ + periodNs / 2) / periodNs);
  }

  // Lead time before targetPresentNs to submit eglSwapBuffers so composition
  // stays safely ahead of SurfaceFlinger's latch cutoff without queueing extra
  // frames in BufferQueue.
  static int64_t submitLead(int64_t periodNs, int64_t framePeriodNs) {
    const int64_t desired = std::max<int64_t>(periodNs, 12'000'000);
    return std::min<int64_t>(desired, framePeriodNs / 2);
  }

  // Minimum time before a VSync that SurfaceFlinger can still realistically
  // latch a newly submitted buffer.
  static int64_t minLatchLead(int64_t periodNs) {
    return std::min<int64_t>(periodNs / 2, 6'000'000);
  }

  Plan plan(int64_t nowNs, bool mission, const VsyncInfo& vsync) {
    if (!hasMode_ || lastMission_ != mission) {
      lastTargetPresentNs_ = fallbackNextFlipNs_ = 0;
      hasMode_ = true;
      lastMission_ = mission;
    }

    const bool hardwareGrid = vsync.valid && vsync.anchorNs > 0 &&
                              vsync.periodNs >= kMinPeriodNs &&
                              vsync.periodNs <= kMaxPeriodNs;
    if (!hardwareGrid) {
      lastTargetPresentNs_ = 0;
      return planFallback(nowNs, mission);
    }

    fallbackNextFlipNs_ = 0;
    const int64_t p = vsync.periodNs;
    const int64_t stride = computeStride(p);
    const int64_t framePeriod = stride * p;
    const int64_t latchLead = minLatchLead(p);
    // At 60 FPS a half-frame lead leaves only ~2.3 ms before the 60 Hz
    // latch cutoff. Allow 4 ms of wake-up jitter without adding a full tick.
    const int64_t lead = targetPeriodNs_ <= 17'000'000
        ? std::min(framePeriod, std::max(submitLead(p, framePeriod), latchLead + 4'000'000))
        : submitLead(p, framePeriod);
    const int64_t earliest = snapCeil(nowNs + latchLead, vsync.anchorNs, p);

    if (!mission) {
      // Menu animations and video can flip at 60 Hz; throttle to 30 Hz without
      // blocking the guest clock, while still staying aligned to hardware VSync.
      int64_t target = earliest;
      if (lastTargetPresentNs_ > 0) {
        const int64_t desired = std::max(
            snapNearest(lastTargetPresentNs_ + framePeriod, vsync.anchorNs, p),
            lastTargetPresentNs_ + p);
        if (targetPeriodNs_ > 17'000'000 && earliest < desired && nowNs + 2'000'000 < desired - lead) {
          return Plan{false, false, 0, 0, 0, stride, p, vsync.generation};
        }
        target = std::max(desired, earliest);
      }
      lastTargetPresentNs_ = target;
      return Plan{true, true, 0, target - p / 2, target, stride, p, vsync.generation};
    }

    int64_t target = 0;
    if (lastTargetPresentNs_ == 0) {
      target = snapCeil(nowNs + lead, vsync.anchorNs, p);
    } else {
      const int64_t desired = std::max(
          snapNearest(lastTargetPresentNs_ + framePeriod, vsync.anchorNs, p),
          lastTargetPresentNs_ + p);
      target = desired < earliest ? earliest : desired;
    }

    const int64_t submitAt = target - lead;
    lastTargetPresentNs_ = target;
    return Plan{
        true,
        true,
        nowNs < submitAt ? submitAt : 0,
        target - p / 2,
        target,
        stride,
        p,
        vsync.generation,
    };
  }

  // A refresh switch during sleep can move the target earlier as well as later.
  void onWakeup(int64_t nowNs, const VsyncInfo& vsync, Plan& plan) {
    if (!plan.present) return;
    if (!plan.usePresentationTime) {
      if (lastMission_) {
        // Re-apply the bounded recovery rule using actual post-sleep time.
        const int64_t prevDue = plan.sleepUntilNs > 0 ? plan.sleepUntilNs : nowNs;
        fallbackNextFlipNs_ =
            std::max(prevDue, nowNs - targetPeriodNs_ / 2) +
            targetPeriodNs_;
      }
      return;
    }
    const int64_t p = vsync.periodNs;
    if (!vsync.valid || vsync.anchorNs <= 0 || p < kMinPeriodNs || p > kMaxPeriodNs) {
      plan.usePresentationTime = false;
      return;
    }
    const int64_t earliest = snapCeil(nowNs + minLatchLead(p), vsync.anchorNs, p);
    const bool changed = vsync.generation != plan.generation || p != plan.periodNs;
    if (changed || earliest > plan.targetPresentNs) {
      plan.periodNs = p;
      plan.generation = vsync.generation;
      plan.stride = computeStride(p);
      plan.targetPresentNs = earliest;
      plan.presentationTimeNs = earliest - p / 2;
      lastTargetPresentNs_ = earliest;
    }
  }

 private:
  Plan planFallback(int64_t nowNs, bool mission) {
    if (mission) {
      int64_t wakeAt = 0;
      if (fallbackNextFlipNs_ > 0 && nowNs < fallbackNextFlipNs_) {
        wakeAt = fallbackNextFlipNs_;
      }
      const int64_t prev = fallbackNextFlipNs_ > 0 ? fallbackNextFlipNs_ : nowNs;
      fallbackNextFlipNs_ =
          std::max(prev, (wakeAt > 0 ? wakeAt : nowNs) - targetPeriodNs_ / 2) +
          targetPeriodNs_;
      return Plan{true, false, wakeAt, 0, 0, 0};
    }
    if (targetPeriodNs_ <= 17'000'000) return Plan{};
    if (fallbackNextFlipNs_ > 0 && nowNs + 2'000'000 < fallbackNextFlipNs_) {
      return Plan{false, false, 0, 0, 0, 0};
    }
    fallbackNextFlipNs_ =
        std::max(fallbackNextFlipNs_, nowNs - 2'000'000) + targetPeriodNs_;
    return Plan{true, false, 0, 0, 0, 0};
  }

  int64_t targetPeriodNs_ = kTargetPeriod30Ns;
  int64_t lastTargetPresentNs_ = 0;
  int64_t fallbackNextFlipNs_ = 0;
  bool hasMode_ = false;
  bool lastMission_ = false;
};

// Smooths the observed hardware VSync period from AChoreographer callbacks
// while rejecting multi-VSync gaps or refresh-rate-switch transients.
class VsyncEstimator {
 public:
  static constexpr int64_t kMaxAnchorAgeNs = 2'000'000'000;

  void invalidate() {
    prevFrameNs_ = 0;
    anchorNs_ = 0;
    lastSampleNs_ = 0;
    ++generation_;
  }

  void setNominal(int64_t nominalPeriodNs) {
    if (nominalPeriodNs < FramePacer::kMinPeriodNs ||
        nominalPeriodNs > FramePacer::kMaxPeriodNs) {
      return;
    }
    if (nominalNs_ != nominalPeriodNs) {
      nominalNs_ = nominalPeriodNs;
      measuredNs_ = double(nominalPeriodNs);
      invalidate();
    }
  }

  void onFrame(int64_t frameTimeNs, int64_t presentAnchorNs = 0) {
    if (frameTimeNs <= 0 || frameTimeNs <= prevFrameNs_) return;
    if (prevFrameNs_ > 0) {
      const int64_t dt = frameTimeNs - prevFrameNs_;
      if (nominalNs_ > 0) {
        const int64_t lo = nominalNs_ * 92 / 100;
        const int64_t hi = nominalNs_ * 108 / 100;
        if (dt >= lo && dt <= hi) {
          measuredNs_ += (double(dt) - measuredNs_) * 0.125;
        }
      } else if (dt >= FramePacer::kMinPeriodNs &&
                 dt <= FramePacer::kMaxPeriodNs) {
        if (measuredNs_ <= 0.0) measuredNs_ = double(dt);
        else if (dt >= int64_t(measuredNs_ * 0.92) &&
                 dt <= int64_t(measuredNs_ * 1.08)) {
          measuredNs_ += (double(dt) - measuredNs_) * 0.125;
        }
      }
    }
    prevFrameNs_ = frameTimeNs;
    anchorNs_ = presentAnchorNs > 0 ? presentAnchorNs : frameTimeNs;
    lastSampleNs_ = frameTimeNs;
  }

  FramePacer::VsyncInfo snapshot(int64_t nowNs = 0) const {
    const int64_t period =
        measuredNs_ > 0.0 ? int64_t(measuredNs_ + 0.5) : nominalNs_;
    const bool fresh = nowNs <= 0 || (lastSampleNs_ > 0 && nowNs - lastSampleNs_ <= kMaxAnchorAgeNs);
    const bool ok = fresh && anchorNs_ > 0 && period >= FramePacer::kMinPeriodNs &&
                    period <= FramePacer::kMaxPeriodNs;
    return FramePacer::VsyncInfo{ok, anchorNs_, period, generation_};
  }

 private:
  int64_t nominalNs_ = 0;
  int64_t prevFrameNs_ = 0;
  int64_t anchorNs_ = 0;
  int64_t lastSampleNs_ = 0;
  uint64_t generation_ = 0;
  double measuredNs_ = 0.0;
};

}  // namespace rt::gpu::android
