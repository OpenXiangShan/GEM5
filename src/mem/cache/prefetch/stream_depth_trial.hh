/* Copyright (c) 2026 XiangShan. All rights reserved. */
#ifndef __MEM_CACHE_PREFETCH_STREAM_DEPTH_TRIAL_HH__
#define __MEM_CACHE_PREFETCH_STREAM_DEPTH_TRIAL_HH__

#include <algorithm>
#include <cstdint>

namespace gem5::prefetch
{

// Keep a fixed reference and a shadow proposal. Only the selected depth
// issues requests. Sequential trials use observable costs, not a simulated
// counterfactual: phase changes and delayed cache outcomes remain limitations.
class StreamDepthTrial
{
  public:
    struct Config
    {
        unsigned windows = 8;
        unsigned settle = 2;
        unsigned gainPct = 1;
        unsigned lossPct = 5;
        unsigned missTolerancePct = 2;
        unsigned maxRejects = 2;
        unsigned holdWindows = 64;
    };
    enum class Mode { Fixed, Trial, Verify, Adaptive, Locked };
    enum class Action {
        None, Start, Bracket, Accept, Reject, EarlyReject, LeaseEnd,
        ControllerFixed
    };
    struct Decision
    {
        Mode before;
        Mode after;
        Action action = Action::None;
    };

    StreamDepthTrial(Config config, unsigned initial)
        : cfg(config), fixedDepth(initial), candidate(initial),
          selected(initial), settling(config.settle)
    {}

    unsigned depth() const { return selected; }
    unsigned failures() const { return rejected; }
    Mode mode() const { return phase; }

    Decision observe(unsigned proposal, uint64_t ticks, uint64_t misses,
                     bool controllerFixed = false)
    {
        Decision result{phase, phase};
        if (phase == Mode::Locked)
            return result;
        if (controllerFixed) {
            phase = Mode::Locked;
            selected = fixedDepth;
            result.after = phase;
            result.action = Action::ControllerFixed;
            return result;
        }
        if (phase == Mode::Adaptive) {
            if (++measured >= cfg.holdWindows) {
                enter(Mode::Fixed, fixedDepth);
                result.action = Action::LeaseEnd;
            }
            result.after = phase;
            return result;
        }
        if (settling) {
            --settling;
            return result;
        }
        if (phase == Mode::Fixed) {
            if (proposal == fixedDepth) {
                measured = 0;
                sum = {};
                candidate = proposal;
                return result;
            }
            // Require a stable shadow proposal while measuring its reference.
            if (proposal != candidate) {
                candidate = proposal;
                measured = 0;
                sum = {};
            }
        }
        sum.ticks += ticks;
        sum.misses += misses;
        ++measured;
        if (phase == Mode::Trial && measured >= std::min(2U, cfg.windows) &&
            100 * sum.ticks * cfg.windows >
                (100 + cfg.lossPct) * reference.ticks * measured) {
            reject();
            result.action = Action::EarlyReject;
        } else if (measured >= cfg.windows) {
            if (phase == Mode::Fixed) {
                reference = sum;
                enter(Mode::Trial, candidate);
                result.action = Action::Start;
            } else if (phase == Mode::Trial) {
                trial = sum;
                enter(Mode::Verify, fixedDepth);
                result.action = Action::Bracket;
            } else {
                // Demand windows have equal size. Require a gain against BOTH
                // bracketing fixed measurements, with no material miss growth.
                const bool faster = 100 * trial.ticks <= (100 - cfg.gainPct) *
                    std::min(reference.ticks, sum.ticks);
                const bool missesOk = 100 * trial.misses <=
                    (100 + cfg.missTolerancePct) *
                    std::min(reference.misses, sum.misses);
                if (faster && missesOk) {
                    enter(Mode::Adaptive, candidate);
                    result.action = Action::Accept;
                } else {
                    reject();
                    result.action = Action::Reject;
                }
            }
        }
        result.after = phase;
        return result;
    }

  private:
    struct Score { uint64_t ticks = 0, misses = 0; };
    void enter(Mode mode, unsigned depth)
    {
        phase = mode;
        selected = depth;
        measured = 0;
        sum = {};
        settling = cfg.settle;
    }
    void reject()
    {
        ++rejected;
        enter(rejected >= cfg.maxRejects ? Mode::Locked : Mode::Fixed,
              fixedDepth);
    }

    const Config cfg;
    const unsigned fixedDepth;
    unsigned candidate;
    unsigned selected;
    Mode phase = Mode::Fixed;
    unsigned settling;
    unsigned measured = 0;
    unsigned rejected = 0;
    Score sum, reference, trial;
};

} // namespace gem5::prefetch
#endif
