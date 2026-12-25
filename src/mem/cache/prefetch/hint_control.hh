#ifndef __MEM_CACHE_PREFETCH_HINT_CONTROL_HH__
#define __MEM_CACHE_PREFETCH_HINT_CONTROL_HH__

#include <array>
#include <cassert>
#include <cstdint>

namespace gem5::prefetch
{

// Per-LLDT-row feedback for the cooperative Hint path. This table is separate
// from the eight shared Field/Edge/Shortcut controls, so those paths cannot
// replace or invalidate Hint state.
class HintControl
{
  public:
    static constexpr unsigned Rows = 64;
    static constexpr unsigned Lanes = 2;
    static constexpr int MinScore = -4;
    static constexpr int MaxScore = 3;
    static constexpr unsigned ProbePeriod = 16;
    static constexpr int TimelyReward = 2;
    static constexpr int NegativeReward = -1;

    enum class Settlement : uint8_t
    {
        Written,
        PortRejected,
        Stale,
        Duplicate
    };

    struct SettlementResult
    {
        Settlement status = Settlement::Stale;
        bool saturated = false;
    };

    struct Decision
    {
        bool allowed = false;
        uint32_t ref = 0;
        uint8_t tier = 0;
        bool probe = false;
        bool portRejected = false;
    };

    struct Snapshot
    {
        std::array<int8_t, Lanes> score{};
        std::array<uint8_t, Lanes> probe{};
        uint16_t generation = 0;
    };

    HintControl() = default;

    Decision choose(unsigned row, unsigned lane, uint64_t cycle);
    SettlementResult settleOnce(bool &settled, uint32_t ref, unsigned row,
                                unsigned lane, int reward, uint64_t cycle);

    void invalidateRow(unsigned row);
    void clearDomain();

    static bool isReference(uint32_t ref)
    { return (ref & ReferenceTag) != 0; }

    unsigned rowOf(uint32_t ref) const;
    uint32_t reference(unsigned row) const;
    bool validReference(unsigned row, uint32_t ref) const;
    bool validReference(uint32_t ref) const;

    Snapshot snapshot(unsigned row) const;

  private:
    static constexpr uint32_t ReferenceTag = uint32_t(1) << 31;
    static constexpr uint32_t GenerationMask = 0x7fff;
    static constexpr uint32_t ReferenceMask =
        ReferenceTag | (GenerationMask << 7) | 0x7f;

    // Two signed 3-bit scores and two 4-bit probes fit in one 16-bit word.
    struct Row
    {
        uint16_t generation = 0;
        uint16_t state = 0;
    };
    static_assert(sizeof(Row) == 4);

    std::array<Row, Rows> rows{};
    uint64_t portCycle = 0;
    bool portUsed = false;

    bool claimWrite(uint64_t cycle);
    void resetRow(Row &row);

    static int getScore(const Row &row, unsigned lane);
    static void setScore(Row &row, unsigned lane, int score);
    static uint8_t getProbe(const Row &row, unsigned lane);
    static void setProbe(Row &row, unsigned lane, uint8_t probe);
};

inline bool
HintControl::claimWrite(uint64_t cycle)
{
    if (portCycle != cycle) {
        portCycle = cycle;
        portUsed = false;
    }
    if (portUsed)
        return false;
    portUsed = true;
    return true;
}

inline void
HintControl::resetRow(Row &row)
{
    row.state = 0;
    row.generation = uint16_t((row.generation + 1) & GenerationMask);
}

inline int
HintControl::getScore(const Row &row, unsigned lane)
{
    const unsigned shift = lane * 3;
    const unsigned bits = (row.state >> shift) & 0x7;
    return (bits & 0x4) ? int(bits) - 8 : int(bits);
}

inline void
HintControl::setScore(Row &row, unsigned lane, int score)
{
    const unsigned shift = lane * 3;
    const uint16_t mask = uint16_t(0x7u << shift);
    const uint16_t bits = uint16_t((unsigned(score) & 0x7u) << shift);
    row.state = uint16_t((row.state & ~mask) | bits);
}

inline uint8_t
HintControl::getProbe(const Row &row, unsigned lane)
{
    const unsigned shift = 6 + lane * 4;
    return uint8_t((row.state >> shift) & 0xf);
}

inline void
HintControl::setProbe(Row &row, unsigned lane, uint8_t probe)
{
    const unsigned shift = 6 + lane * 4;
    const uint16_t mask = uint16_t(0xfu << shift);
    const uint16_t bits = uint16_t((unsigned(probe) & 0xfu) << shift);
    row.state = uint16_t((row.state & ~mask) | bits);
}

inline HintControl::Decision
HintControl::choose(unsigned row, unsigned lane, uint64_t cycle)
{
    Decision decision;
    if (row >= Rows || lane >= Lanes)
        return decision;

    auto &entry = rows[row];
    decision.ref = reference(row);
    decision.tier = getScore(entry, 0) < -1 ? 0 :
        getScore(entry, 1) >= 2 ? 2 : 1;
    if (decision.tier > lane) {
        decision.allowed = true;
        return decision;
    }

    if (!claimWrite(cycle)) {
        decision.portRejected = true;
        return decision;
    }

    const auto probe = uint8_t((getProbe(entry, lane) + 1) & 0xf);
    setProbe(entry, lane, probe);
    decision.allowed = probe == 0;
    decision.probe = decision.allowed;
    return decision;
}

inline HintControl::SettlementResult
HintControl::settleOnce(bool &settled, uint32_t ref, unsigned row,
                        unsigned lane, int reward, uint64_t cycle)
{
    if (settled)
        return {Settlement::Duplicate, false};
    assert(reward != 0);
    settled = true;

    if (row >= Rows || lane >= Lanes || !validReference(row, ref))
        return {Settlement::Stale, false};
    if (!claimWrite(cycle))
        return {Settlement::PortRejected, false};

    auto &entry = rows[row];
    const int before = getScore(entry, lane);
    const int requested = before + reward;
    const int next = requested < MinScore ? MinScore :
        requested > MaxScore ? MaxScore : requested;
    setScore(entry, lane, next);
    return {Settlement::Written, next != requested};
}

inline void
HintControl::invalidateRow(unsigned row)
{
    if (row >= Rows)
        return;
    resetRow(rows[row]);
}

inline void
HintControl::clearDomain()
{
    for (auto &row : rows)
        resetRow(row);
}

inline uint32_t
HintControl::reference(unsigned row) const
{
    if (row >= Rows)
        return 0;
    return ReferenceTag | (uint32_t(rows[row].generation) << 7) | (row + 1);
}

inline unsigned
HintControl::rowOf(uint32_t ref) const
{
    if (!isReference(ref) || (ref & ~ReferenceMask))
        return Rows;
    const unsigned slot = ref & 0x7f;
    return slot && slot <= Rows ? slot - 1 : Rows;
}

inline bool
HintControl::validReference(unsigned row, uint32_t ref) const
{
    if (row >= Rows || !isReference(ref) || (ref & ~ReferenceMask) ||
        (ref & 0x7f) != row + 1)
        return false;
    return uint16_t((ref >> 7) & GenerationMask) == rows[row].generation;
}

inline bool
HintControl::validReference(uint32_t ref) const
{
    return validReference(rowOf(ref), ref);
}

inline HintControl::Snapshot
HintControl::snapshot(unsigned row) const
{
    Snapshot snapshot;
    if (row >= Rows)
        return snapshot;
    const auto &entry = rows[row];
    for (unsigned lane = 0; lane < Lanes; ++lane) {
        snapshot.score[lane] = int8_t(getScore(entry, lane));
        snapshot.probe[lane] = getProbe(entry, lane);
    }
    snapshot.generation = entry.generation;
    return snapshot;
}

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_HINT_CONTROL_HH__
