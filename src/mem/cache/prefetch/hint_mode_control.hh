// L1-side interpretation of the v5.5 Scan and TPL2 hint modes.
#ifndef __MEM_CACHE_PREFETCH_HINT_MODE_CONTROL_HH__
#define __MEM_CACHE_PREFETCH_HINT_MODE_CONTROL_HH__

#include <algorithm>
#include <cstdint>

namespace gem5::prefetch::hint_mode
{

constexpr unsigned ModeCount = 4;
constexpr unsigned ScanLimit = 4;
constexpr unsigned Tpl2Limit = 8;
constexpr unsigned ProbeWindow = 32;

enum class Mode : uint8_t
{
    A = 0,
    B = 1,
    C = 2,
    D = 3,
};

constexpr Mode
mode(unsigned value)
{
    // An unknown value is not a new policy. Keep the production reference.
    return value < ModeCount ? Mode(value) : Mode::A;
}

constexpr unsigned
tier(unsigned value)
{
    return value < 4 ? value : 3;
}

constexpr unsigned
scanTierLimit(unsigned value)
{
    switch (tier(value)) {
      case 3: return 4;
      case 2: return 2;
      case 1: return 1;
      default: return 0;
    }
}

constexpr unsigned
tpl2TierLimit(unsigned value)
{
    switch (tier(value)) {
      case 3: return 8;
      case 2: return 4;
      case 1: return 2;
      default: return 0;
    }
}

constexpr unsigned
scanCap(Mode value, unsigned native)
{
    return value == Mode::A ? native : std::min(native, ScanLimit);
}

constexpr unsigned
tpl2Cap(Mode value, unsigned degree)
{
    return value == Mode::A ? degree : std::min(degree, Tpl2Limit);
}

// A Scan batch latches this plan before any field is translated. For a tier-0
// probe, processLimit preserves in-order same-batch dedup while only the
// selected field is offered for admission.
struct ScanPlan
{
    unsigned fieldLimit{0};
    unsigned processLimit{0};
    unsigned probeField{0};
    bool probe{false};
    bool skip{false};
};

constexpr ScanPlan
planScan(Mode value, unsigned available, unsigned tierValue, bool sampled,
         unsigned probeField)
{
    if (value == Mode::A)
        return {available, available, 0, false, false};

    const unsigned capped = std::min(available, ScanLimit);
    if (value == Mode::B || value == Mode::D)
        return {capped, capped, 0, false, false};

    const unsigned t = tier(tierValue);
    if (t) {
        const unsigned limit = std::min(capped, scanTierLimit(t));
        return {limit, limit, 0, false, false};
    }
    if (!sampled || !capped)
        return {0, 0, 0, false, true};

    const unsigned field = probeField % capped;
    return {1, field + 1, field, true, false};
}

struct Tpl2Plan
{
    unsigned limit{0};
    bool probe{false};
    unsigned tier{3};
};

constexpr Tpl2Plan
planTpl2(Mode value, unsigned remainingDegree, unsigned tierValue,
         bool sampled)
{
    if (value == Mode::A)
        return {remainingDegree, false, tier(tierValue)};

    const unsigned capped = std::min(remainingDegree, Tpl2Limit);
    if (value == Mode::B || value == Mode::D)
        return {capped, false, 3};

    const unsigned t = tier(tierValue);
    if (t)
        return {std::min(capped, tpl2TierLimit(t)), false, t};
    if (!sampled || !capped)
        return {0, false, 0};
    return {1, true, 0};
}

// Exactly one sample in every aligned block of 32 qualified events. The phase
// advances by a coprime stride in every block, so a 32-event workload cannot
// lock to one sample position. The first sample occurs on the 32nd event.
class ProbeSampler32
{
  public:
    bool
    sample()
    {
        const bool selected = position == phase;
        if (++position == ProbeWindow) {
            position = 0;
            phase = (phase + 7) & (ProbeWindow - 1);
        }
        samplesCount += selected;
        return selected;
    }

    uint64_t samples() const { return samplesCount; }

  private:
    static_assert((ProbeWindow & (ProbeWindow - 1)) == 0,
                  "Probe window must be a power of two");
    unsigned position{0};
    unsigned phase{ProbeWindow - 1};
    uint64_t samplesCount{0};
};

// Rotate the selected field across tier-0 probes as well as rotating the
// sampling phase. A non-rotating field-0 probe would remain phase-locked even
// when the batch schedule itself is dithered.
class ScanProbeSampler
{
  public:
    bool sample() { return sampler.sample(); }

    unsigned
    field(unsigned available)
    {
        if (!available)
            return 0;
        const unsigned selected = fieldCursor % available;
        fieldCursor = (fieldCursor + 1) & 3;
        return selected;
    }

    uint64_t samples() const { return sampler.samples(); }

  private:
    ProbeSampler32 sampler;
    unsigned fieldCursor{0};
};

} // namespace gem5::prefetch::hint_mode

#endif // __MEM_CACHE_PREFETCH_HINT_MODE_CONTROL_HH__
