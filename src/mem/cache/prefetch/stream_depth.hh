/* Copyright (c) 2026 XiangShan. All rights reserved. */
#ifndef __MEM_CACHE_PREFETCH_STREAM_DEPTH_HH__
#define __MEM_CACHE_PREFETCH_STREAM_DEPTH_HH__

#include <algorithm>
#include <cstdint>

namespace gem5::prefetch
{

// Bounded source-level feedback. State survives statistics resets; no stats
// object is consulted by the policy. Outcomes can cross window boundaries.
class StreamDepthControl
{
  public:
    struct Config
    {
        unsigned minDepth = 16;
        unsigned maxDepth = 128;
        unsigned window = 4096;
        unsigned minSamples = 128;
        unsigned lowUsefulPct = 40;
        unsigned highUsefulPct = 75;
        unsigned latePct = 20;
        unsigned confirmWindows = 2;
        unsigned cooldownWindows = 1;
        bool shrinkTimely = false;
        unsigned timelyPct = 2;
        unsigned fallbackReversals = 0;
        unsigned fallbackLowQuality = 0;
        unsigned fallbackWindow = 64;
    };
    struct Samples
    {
        uint64_t demands = 0;
        uint64_t useful = 0;
        uint64_t unused = 0;
        uint64_t late = 0;
        uint64_t dequeued = 0;
    };
    enum class Reason {
        Hold, Sparse, Cooldown, LowQuality, Late, Timely,
        UnstableFallback, PoorFallback, Fixed
    };
    struct Decision
    {
        bool complete = false;
        unsigned before = 0;
        unsigned after = 0;
        Reason reason = Reason::Hold;
        Samples samples;
    };

    StreamDepthControl(Config config, unsigned initial)
        : cfg(config), initialDepth(initial), current(initial)
    {}

    void useful() { counts.useful++; }
    void unused() { counts.unused++; }
    void late() { counts.late++; }
    void dequeued() { counts.dequeued++; }
    unsigned depth() const { return current; }
    bool fixed() const { return fixedMode; }

    Decision demand()
    {
        if (++counts.demands < cfg.window)
            return {};
        Decision result{true, current, current, Reason::Hold, counts};
        counts = {};
        if (fixedMode) {
            result.reason = Reason::Fixed;
            return result;
        }
        if (++monitorWindows > cfg.fallbackWindow) {
            monitorWindows = 1;
            reversals = 0;
            changeDirection = 0;
        }
        const auto &outcome = result.samples;
        const auto matched = outcome.useful + outcome.late;
        const auto total = matched + outcome.unused;
        poorWindows = total >= cfg.minSamples &&
            100 * matched < cfg.lowUsefulPct * total ? poorWindows + 1 : 0;
        if (cfg.fallbackLowQuality &&
            poorWindows >= cfg.fallbackLowQuality)
            return fallback(result, Reason::PoorFallback);
        if (cooldown) {
            --cooldown;
            resetVote();
            result.reason = Reason::Cooldown;
            return result;
        }
        const auto &s = result.samples;
        const uint64_t demanded = s.useful + s.late;
        // A demand that catches a queued or in-flight prefetch confirms the
        // address prediction, although it did not get timely service. Pure
        // prefetch hits and late demand merges are separate cache outcomes.
        // Excluding late matches would classify an all-late stream as low
        // quality (or sparse) and could shorten an already insufficient lead.
        const uint64_t resolved = demanded + s.unused;
        if (resolved < cfg.minSamples) {
            resetVote();
            result.reason = Reason::Sparse;
            return result;
        }
        int direction = 0;
        if (100 * demanded < cfg.lowUsefulPct * resolved) {
            direction = -1;
            result.reason = Reason::LowQuality;
        } else if (100 * demanded >= cfg.highUsefulPct * resolved &&
                   demanded >= cfg.minSamples) {
            if (100 * s.late >= cfg.latePct * demanded) {
                direction = 1;
                result.reason = Reason::Late;
            } else if (cfg.shrinkTimely &&
                       100 * s.late <= cfg.timelyPct * demanded) {
                // Optional exploration: timely service may permit less
                // residency. This is a heuristic, not proof of early eviction.
                direction = -1;
                result.reason = Reason::Timely;
            }
        }
        if (!direction) {
            resetVote();
            return result;
        }
        votes = direction == lastDirection ? votes + 1 : 1;
        lastDirection = direction;
        if (votes < cfg.confirmWindows)
            return result;
        resetVote();
        const unsigned next = direction > 0 ?
            std::min(current * 2, cfg.maxDepth) :
            std::max(current / 2, cfg.minDepth);
        if (next != current) {
            if (changeDirection && changeDirection != direction)
                ++reversals;
            changeDirection = direction;
            if (cfg.fallbackReversals && reversals >= cfg.fallbackReversals)
                return fallback(result, Reason::UnstableFallback);
            current = next;
            cooldown = cfg.cooldownWindows;
        }
        result.after = current;
        return result;
    }

  private:
    void resetVote() { votes = 0; lastDirection = 0; }
    Decision fallback(Decision result, Reason reason)
    {
        fixedMode = true;
        current = initialDepth;
        resetVote();
        result.after = current;
        result.reason = reason;
        return result;
    }
    const Config cfg;
    const unsigned initialDepth;
    unsigned current;
    bool fixedMode = false;
    unsigned monitorWindows = 0;
    unsigned reversals = 0;
    unsigned poorWindows = 0;
    int changeDirection = 0;
    Samples counts;
    unsigned votes = 0;
    unsigned cooldown = 0;
    int lastDirection = 0;
};

} // namespace gem5::prefetch
#endif
