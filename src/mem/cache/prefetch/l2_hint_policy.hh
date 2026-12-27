#ifndef __MEM_CACHE_PREFETCH_L2_HINT_POLICY_HH__
#define __MEM_CACHE_PREFETCH_L2_HINT_POLICY_HH__

#include <algorithm>
#include <array>
#include <cstdint>

namespace gem5::prefetch
{

// Bounded, ID-free L2 admission policy for LLDPScan and TPL2 hints.
//
// Decisions use only the configured source, the current cycle, and outcomes
// already observed by L2.  Events are batched by cycle and committed at the
// next cycle, so feedback never affects a request from the same cycle.
class L2HintPolicy
{
  public:
    enum class Mode : uint8_t
    {
        A = 0,
        B = 1,
        C = 2,
        D = 3,
    };

    enum class Source : uint8_t
    {
        LLDPScan = 0,
        TPL2 = 1,
    };

    enum class Outcome : uint8_t
    {
        Timely = 0,
        Unused,
        Duplicate,
        Pressure,
    };

    enum class LinkAdmission : uint8_t
    {
        Bypassed = 0,
        Accepted,
        ArbitrationLost,
        Full,
    };

    enum class BankAdmission : uint8_t
    {
        Accepted = 0,
        ArbitrationLost,
    };

    struct Config
    {
        Mode scanMode{Mode::A};
        Mode tpl2Mode{Mode::A};
        unsigned linkCycles{0};
        unsigned returnCycles{4};
    };

    struct Snapshot
    {
        unsigned tier{3};
        unsigned returnedTier{3};
        unsigned badStreak{0};
        unsigned noSampleWindows{0};
        unsigned pendingReturns{0};
        unsigned pendingLinks{0};
        unsigned linkCycles{0};
        unsigned windowTrainEvents{0};
        unsigned windowTimely{0};
        unsigned windowUnused{0};
        unsigned windowDuplicate{0};
        unsigned windowPressure{0};
        unsigned windowReliable{0};
        uint64_t windowClosures{0};
        uint64_t insufficientWindows{0};
        uint64_t tierDowns{0};
        uint64_t tierUps{0};
        uint64_t tierProbeUps{0};
        uint64_t returnUpdates{0};
        uint64_t returnCoalesced{0};
        std::array<uint64_t, 4> windowsAtTier{};
        std::array<uint64_t, 4> candidatesAtTier{};
        std::array<uint64_t, 4> insufficientAtTier{};
    };

    static constexpr unsigned SourceCount = 2;
    static constexpr unsigned Banks = 4;
    static constexpr unsigned WindowEvents = 256;
    static constexpr unsigned MinReliableSamples = 16;
    static constexpr unsigned NoSampleRecoveryWindows = 32;
    static constexpr unsigned ReturnSlots = 4;
    static constexpr unsigned MaxLinkCycles = 4;

    L2HintPolicy();
    explicit L2HintPolicy(const Config &config);

    Mode mode(Source source) const;
    bool controlled(Source source) const;
    bool learns(Source source) const;
    bool anyLearner() const;
    unsigned linkCycles() const
    {
        return std::min(config.linkCycles, MaxLinkCycles);
    }
    unsigned returnCycles() const { return config.returnCycles; }

    unsigned currentTier(Source source) const;
    unsigned returnedTier(Source source, uint64_t cycle);

    LinkAdmission admitToLink(Source source, uint64_t cycle);
    BankAdmission admitToBank(Source source, unsigned bank, uint64_t cycle);
    bool policyAdmit(Source source, uint64_t cycle);

    void recordTrainingEvent(uint64_t cycle);
    void recordOutcome(Source source, Outcome outcome, uint64_t cycle);
    Snapshot snapshot(Source source, uint64_t cycle);
    Snapshot peek(Source source) const;

  private:
    struct WindowCounts
    {
        uint16_t timely{0};
        uint16_t unused{0};
        uint16_t duplicate{0};
        uint16_t pressure{0};
    };

    struct BatchCounts
    {
        uint32_t timely{0};
        uint32_t unused{0};
        uint32_t duplicate{0};
        uint32_t pressure{0};
    };

    struct SourceState
    {
        Mode mode{Mode::A};
        uint8_t tier{3};
        uint8_t returnedTier{3};
        uint8_t badStreak{0};
        uint8_t noSampleWindows{0};
        uint8_t sampleBlockPos{0};
        uint8_t samplePhase{0};
        uint8_t sampleBlockPhase{0};
        WindowCounts window{};
        BatchCounts batch{};
        uint64_t windowClosures{0};
        uint64_t insufficientWindows{0};
        uint64_t tierDowns{0};
        uint64_t tierUps{0};
        uint64_t tierProbeUps{0};
        uint64_t returnUpdates{0};
        uint64_t returnCoalesced{0};
        std::array<uint64_t, 4> windowsAtTier{};
        std::array<uint64_t, 4> candidatesAtTier{};
        std::array<uint64_t, 4> insufficientAtTier{};
    };

    struct ReturnUpdate
    {
        uint64_t visibleCycle{0};
        uint8_t tier{3};
    };

    struct LinkSlot
    {
        uint64_t readyCycle{0};
        bool used{false};
    };

    Config config{};
    std::array<SourceState, SourceCount> states{};

    bool batchActive{false};
    uint64_t batchCycle{0};
    uint32_t batchTrainEvents{0};
    uint32_t windowTrainEvents{0};

    bool linkAccepted{false};
    uint64_t lastLinkAcceptedCycle{0};
    std::array<bool, Banks> bankUsed{};
    std::array<uint64_t, Banks> lastBankCycle{};

    std::array<LinkSlot, MaxLinkCycles> linkSlots{};

    std::array<std::array<ReturnUpdate, ReturnSlots>, SourceCount>
        pendingReturns{};
    std::array<unsigned, SourceCount> pendingReturnCount{};

    static constexpr unsigned sourceIndex(Source source)
    {
        return static_cast<unsigned>(source);
    }

    static uint16_t saturatingAdd(uint16_t value, uint32_t add);
    static unsigned blockSizeForTier(unsigned tier);
    static unsigned phaseStrideForSource(Source source);

    void beginCycle(uint64_t cycle);
    void commitBatch();
    void evaluateSource(Source source, uint64_t eventCycle);
    void changeTier(Source source, unsigned nextTier, uint64_t eventCycle,
                    bool probe);
    void scheduleReturn(Source source, unsigned tier, uint64_t eventCycle);
    void applyReturns(uint64_t cycle);
    void expireLinks(uint64_t cycle);
    unsigned pendingLinkCount() const;
};

inline L2HintPolicy::L2HintPolicy(const Config &cfg)
    : config(cfg)
{
    auto normalize = [](Mode mode) {
        const unsigned value = static_cast<unsigned>(mode);
        return value <= static_cast<unsigned>(Mode::D) ? mode : Mode::A;
    };

    states[sourceIndex(Source::LLDPScan)].mode = normalize(config.scanMode);
    states[sourceIndex(Source::TPL2)].mode = normalize(config.tpl2Mode);

    // Source-specific phases keep the two samplers out of lockstep.
    states[sourceIndex(Source::LLDPScan)].samplePhase = 17;
    states[sourceIndex(Source::TPL2)].samplePhase = 12;
}

inline L2HintPolicy::L2HintPolicy()
    : L2HintPolicy(Config{})
{
}

inline L2HintPolicy::Mode
L2HintPolicy::mode(Source source) const
{
    return states[sourceIndex(source)].mode;
}

inline bool
L2HintPolicy::controlled(Source source) const
{
    return mode(source) != Mode::A;
}

inline bool
L2HintPolicy::learns(Source source) const
{
    const auto value = mode(source);
    return value == Mode::B || value == Mode::C;
}

inline bool
L2HintPolicy::anyLearner() const
{
    return learns(Source::LLDPScan) || learns(Source::TPL2);
}

inline unsigned
L2HintPolicy::currentTier(Source source) const
{
    return states[sourceIndex(source)].tier;
}

inline unsigned
L2HintPolicy::returnedTier(Source source, uint64_t cycle)
{
    beginCycle(cycle);
    applyReturns(cycle);
    if (mode(source) != Mode::C)
        return 3;
    return states[sourceIndex(source)].returnedTier;
}

inline uint16_t
L2HintPolicy::saturatingAdd(uint16_t value, uint32_t add)
{
    const uint32_t sum = uint32_t(value) + add;
    return sum > 0xffffu ? uint16_t(0xffffu) : uint16_t(sum);
}

inline unsigned
L2HintPolicy::blockSizeForTier(unsigned tier)
{
    switch (tier) {
      case 0: return 32;
      case 1: return 4;
      case 2: return 2;
      default: return 1;
    }
}

inline unsigned
L2HintPolicy::phaseStrideForSource(Source source)
{
    // Odd strides cycle through every position in each power-of-two block.
    return source == Source::LLDPScan ? 5u : 7u;
}

inline void
L2HintPolicy::beginCycle(uint64_t cycle)
{
    if (!batchActive) {
        batchActive = true;
        batchCycle = cycle;
        return;
    }
    if (cycle <= batchCycle)
        return;
    commitBatch();
    batchActive = true;
    batchCycle = cycle;
    applyReturns(cycle);
}

inline L2HintPolicy::LinkAdmission
L2HintPolicy::admitToLink(Source source, uint64_t cycle)
{
    (void)source;
    // The link is shared by all four modes.  Only a zero-cycle link is a
    // direct, timing-identical bypass (the A0 calibration configuration).
    if (linkCycles() == 0)
        return LinkAdmission::Bypassed;
    beginCycle(cycle);
    // A slot whose latency has elapsed is retired before the fullness test.
    // With a one-item/cycle link this makes a continuous stream lossless.
    expireLinks(cycle);

    if (linkAccepted && lastLinkAcceptedCycle == cycle)
        return LinkAdmission::ArbitrationLost;
    if (pendingLinkCount() >= linkCycles())
        return LinkAdmission::Full;

    for (auto &slot : linkSlots) {
        if (!slot.used) {
            slot.used = true;
            slot.readyCycle = cycle + linkCycles();
            break;
        }
    }

    linkAccepted = true;
    lastLinkAcceptedCycle = cycle;
    return LinkAdmission::Accepted;
}

inline void
L2HintPolicy::expireLinks(uint64_t cycle)
{
    for (auto &slot : linkSlots) {
        if (slot.used && slot.readyCycle <= cycle)
            slot.used = false;
    }
}

inline unsigned
L2HintPolicy::pendingLinkCount() const
{
    unsigned count = 0;
    for (const auto &slot : linkSlots)
        count += slot.used;
    return count;
}

inline L2HintPolicy::BankAdmission
L2HintPolicy::admitToBank(Source source, unsigned bank, uint64_t cycle)
{
    (void)source;
    beginCycle(cycle);
    if (bank >= Banks)
        return BankAdmission::ArbitrationLost;
    if (bankUsed[bank] && lastBankCycle[bank] == cycle)
        return BankAdmission::ArbitrationLost;
    bankUsed[bank] = true;
    lastBankCycle[bank] = cycle;
    return BankAdmission::Accepted;
}

inline bool
L2HintPolicy::policyAdmit(Source source, uint64_t cycle)
{
    beginCycle(cycle);
    auto &state = states[sourceIndex(source)];
    if (!learns(source))
        return true;
    ++state.candidatesAtTier[state.tier];
    if (state.mode != Mode::B)
        return true;
    if (state.tier == 3)
        return true;

    const unsigned block = blockSizeForTier(state.tier);
    const unsigned mask = block - 1;
    if (state.sampleBlockPos >= block)
        state.sampleBlockPos = 0;

    // At the 1/2 tier, a two-candidate block alternates the global bank
    // parity every block.  Advancing a phase every block therefore locks the
    // sampler onto two of four banks.  Keep the selected position for a pair
    // of blocks by using the high bit of a 2-bit block phase (0,0,1,1).
    unsigned selected = state.samplePhase & mask;
    if (block == 2)
        selected = (state.sampleBlockPhase >> 1) & 1u;
    const bool admit = state.sampleBlockPos == selected;
    ++state.sampleBlockPos;
    if (state.sampleBlockPos == block) {
        state.sampleBlockPos = 0;
        if (block == 2) {
            state.sampleBlockPhase =
                uint8_t((state.sampleBlockPhase + 1u) & 3u);
        } else {
            state.samplePhase = uint8_t(
                (unsigned(state.samplePhase) + phaseStrideForSource(source)) &
                mask);
        }
    }
    return admit;
}

inline void
L2HintPolicy::recordTrainingEvent(uint64_t cycle)
{
    beginCycle(cycle);
    if (batchTrainEvents < (1u << 20))
        ++batchTrainEvents;
}

inline void
L2HintPolicy::recordOutcome(Source source, Outcome outcome, uint64_t cycle)
{
    beginCycle(cycle);
    auto &batch = states[sourceIndex(source)].batch;
    switch (outcome) {
      case Outcome::Timely:
        if (batch.timely != UINT32_MAX) ++batch.timely;
        break;
      case Outcome::Unused:
        if (batch.unused != UINT32_MAX) ++batch.unused;
        break;
      case Outcome::Duplicate:
        if (batch.duplicate != UINT32_MAX) ++batch.duplicate;
        break;
      case Outcome::Pressure:
        if (batch.pressure != UINT32_MAX) ++batch.pressure;
        break;
    }
}

inline void
L2HintPolicy::commitBatch()
{
    for (unsigned index = 0; index < SourceCount; ++index) {
        auto &state = states[index];
        if (learns(static_cast<Source>(index))) {
            state.window.timely =
                saturatingAdd(state.window.timely, state.batch.timely);
            state.window.unused =
                saturatingAdd(state.window.unused, state.batch.unused);
            state.window.duplicate =
                saturatingAdd(state.window.duplicate, state.batch.duplicate);
            state.window.pressure =
                saturatingAdd(state.window.pressure, state.batch.pressure);
        }
        state.batch = {};
    }

    if (!batchTrainEvents)
        return;

    windowTrainEvents += batchTrainEvents;
    batchTrainEvents = 0;
    while (windowTrainEvents >= WindowEvents) {
        windowTrainEvents -= WindowEvents;
        for (unsigned index = 0; index < SourceCount; ++index) {
            auto &state = states[index];
            if (learns(static_cast<Source>(index)))
                ++state.windowClosures;
            evaluateSource(static_cast<Source>(index), batchCycle);
        }
    }
}

inline void
L2HintPolicy::changeTier(Source source, unsigned nextTier,
                         uint64_t eventCycle, bool probe)
{
    auto &state = states[sourceIndex(source)];
    nextTier = std::min(nextTier, 3u);
    if (state.tier == nextTier)
        return;

    const bool down = nextTier < state.tier;
    state.tier = uint8_t(nextTier);
    if (probe)
        ++state.tierProbeUps;
    else if (down)
        ++state.tierDowns;
    else
        ++state.tierUps;

    state.sampleBlockPos = 0;
    state.sampleBlockPhase = 0;
    if (nextTier < 3)
        state.samplePhase = uint8_t(
            state.samplePhase & (blockSizeForTier(nextTier) - 1));
    state.badStreak = 0;
    state.noSampleWindows = 0;

    if (state.mode == Mode::C)
        scheduleReturn(source, nextTier, eventCycle);
}

inline void
L2HintPolicy::evaluateSource(Source source, uint64_t eventCycle)
{
    auto &state = states[sourceIndex(source)];
    if (!learns(source))
        return;

    const uint32_t timely = state.window.timely;
    const uint32_t unused = state.window.unused;
    const uint32_t duplicate = state.window.duplicate;
    const uint32_t pressure = state.window.pressure;
    const uint32_t reliable = timely + unused + duplicate + pressure;
    const uint32_t resolved = timely + unused;
    const uint32_t resource = duplicate + pressure;
    ++state.windowsAtTier[state.tier];

    if (reliable < MinReliableSamples) {
        ++state.insufficientWindows;
        ++state.insufficientAtTier[state.tier];
        if (state.tier <= 1) {
            if (state.noSampleWindows < 255)
                ++state.noSampleWindows;
            if (state.noSampleWindows >= NoSampleRecoveryWindows)
                changeTier(source, state.tier + 1, eventCycle, true);
        }
        // Keep sparse evidence for the next window.
        return;
    }
    state.noSampleWindows = 0;

    const bool qualityBad = resolved >= 8 && timely * 8u < resolved;
    const bool pressureBad = resource * 8u >= reliable * 7u;
    const bool bad = qualityBad || pressureBad;
    const bool good = !bad && resolved >= 8 && timely * 2u >= resolved &&
        resource * 2u <= reliable;

    if (bad) {
        if (state.tier > 0) {
            state.badStreak = uint8_t(std::min<unsigned>(
                unsigned(state.badStreak) + 1u, 2u));
            if (state.badStreak >= 2)
                changeTier(source, state.tier - 1, eventCycle, false);
        } else {
            state.badStreak = 0;
        }
    } else if (good) {
        state.badStreak = 0;
        if (state.tier < 3)
            changeTier(source, state.tier + 1, eventCycle, false);
    } else {
        state.badStreak = 0;
    }

    state.window = {};
}

inline void
L2HintPolicy::scheduleReturn(Source source, unsigned tier,
                             uint64_t eventCycle)
{
    const unsigned index = sourceIndex(source);
    auto &state = states[index];
    auto &returns = pendingReturns[index];
    auto &count = pendingReturnCount[index];
    const uint64_t visible =
        eventCycle > UINT64_MAX - config.returnCycles ?
            UINT64_MAX : eventCycle + config.returnCycles;
    ++state.returnUpdates;

    if (count == ReturnSlots) {
        auto &last = returns[ReturnSlots - 1];
        last.visibleCycle = std::max(last.visibleCycle, visible);
        last.tier = uint8_t(tier);
        ++state.returnCoalesced;
        return;
    }

    unsigned pos = count;
    while (pos > 0 && returns[pos - 1].visibleCycle > visible) {
        returns[pos] = returns[pos - 1];
        --pos;
    }
    returns[pos] = {visible, uint8_t(tier)};
    ++count;
}

inline void
L2HintPolicy::applyReturns(uint64_t cycle)
{
    for (unsigned index = 0; index < SourceCount; ++index) {
        auto &state = states[index];
        if (state.mode != Mode::C)
            continue;
        auto &returns = pendingReturns[index];
        auto &count = pendingReturnCount[index];
        unsigned consumed = 0;
        while (consumed < count &&
               returns[consumed].visibleCycle <= cycle) {
            state.returnedTier = returns[consumed].tier;
            ++consumed;
        }
        if (!consumed)
            continue;
        for (unsigned i = consumed; i < count; ++i)
            returns[i - consumed] = returns[i];
        count -= consumed;
    }
}

inline L2HintPolicy::Snapshot
L2HintPolicy::snapshot(Source source, uint64_t cycle)
{
    beginCycle(cycle);
    applyReturns(cycle);
    expireLinks(cycle);
    return peek(source);
}

inline L2HintPolicy::Snapshot
L2HintPolicy::peek(Source source) const
{
    const auto &state = states[sourceIndex(source)];
    Snapshot result;
    result.tier = state.tier;
    result.returnedTier = state.returnedTier;
    result.badStreak = state.badStreak;
    result.noSampleWindows = state.noSampleWindows;
    result.pendingReturns = pendingReturnCount[sourceIndex(source)];
    result.pendingLinks = pendingLinkCount();
    result.linkCycles = linkCycles();
    result.windowTrainEvents = windowTrainEvents;
    result.windowTimely = state.window.timely;
    result.windowUnused = state.window.unused;
    result.windowDuplicate = state.window.duplicate;
    result.windowPressure = state.window.pressure;
    result.windowReliable = state.window.timely + state.window.unused +
        state.window.duplicate + state.window.pressure;
    result.windowClosures = state.windowClosures;
    result.insufficientWindows = state.insufficientWindows;
    result.tierDowns = state.tierDowns;
    result.tierUps = state.tierUps;
    result.tierProbeUps = state.tierProbeUps;
    result.returnUpdates = state.returnUpdates;
    result.returnCoalesced = state.returnCoalesced;
    result.windowsAtTier = state.windowsAtTier;
    result.candidatesAtTier = state.candidatesAtTier;
    result.insufficientAtTier = state.insufficientAtTier;
    return result;
}

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_L2_HINT_POLICY_HH__
