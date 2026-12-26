// Temporal prefetch behavior derived from coupledL2 TemporalPrefetch.scala.
#ifndef __MEM_CACHE_PREFETCH_TEMPORAL_LOGIC_HH__
#define __MEM_CACHE_PREFETCH_TEMPORAL_LOGIC_HH__

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include "mem/cache/prefetch/temporal_feedback.hh"
#include "mem/cache/prefetch/temporal_storage.hh"
#include "mem/lldp.hh"

namespace gem5::prefetch::temporal
{
inline uint64_t
hashPC(uint64_t pc)
{
    constexpr uint64_t mask = (1ULL << 22) - 1;
    // RISC-V compressed instruction PCs carry useful information in bit 1.
    pc >>= 1;
    const uint64_t folded = (pc ^ (pc >> 22) ^ (pc >> 44)) & mask;
    return (folded ^ (folded >> 11) ^ ((folded & 511) << 13) ^
            (folded >> 5)) & mask;
}

inline uint64_t placementPC(uint64_t identity)
{ return identity ^ (identity >> 7) ^ (identity >> 13); }

constexpr unsigned
indexBits(unsigned sets)
{
    return sets <= 1 ? 0 : 1 + indexBits(sets / 2);
}

template <unsigned Sets> constexpr uint64_t
indexTag(uint64_t key)
{
    static_assert(Sets && !(Sets & (Sets - 1)),
                  "Indexed keys require power-of-two sets");
    return key >> indexBits(Sets);
}

template <unsigned Sets> constexpr uint64_t
restoreIndexTag(uint64_t tag, unsigned set)
{
    static_assert(Sets && !(Sets & (Sets - 1)),
                  "Indexed keys require power-of-two sets");
    return (tag << indexBits(Sets)) | set;
}

template <unsigned Sets> inline uint64_t
restorePlacementTag(uint64_t tag, unsigned set)
{
    // For at most seven index bits, both folded terms use only stored bits.
    static_assert(indexBits(Sets) <= 7,
                  "Folded key recovery needs a new proof for more sets");
    const auto high = restoreIndexTag<Sets>(tag, 0);
    return high | ((set ^ placementPC(high)) & (Sets - 1));
}

inline uint64_t
metaHash(uint64_t pc, uint64_t trigger)
{
    const uint64_t rotated = ((pc << 5) | (pc >> 37)) & ((1ULL << 42) - 1);
    return trigger ^ (trigger >> 10) ^ (trigger >> 20) ^
        (trigger >> 30) ^ rotated ^ (pc >> 6);
}

constexpr unsigned
implicitMetaBits(unsigned sets)
{
    return sets && !(sets & 1) ? 1 + implicitMetaBits(sets / 2) : 0;
}

template <unsigned Sets> constexpr uint64_t
metaTriggerTag(uint64_t trigger)
{
    static_assert(Sets && implicitMetaBits(Sets) <= 10,
                  "Meta key recovery requires at most ten implicit bits");
    return trigger >> implicitMetaBits(Sets);
}

template <unsigned Sets> inline uint64_t
restoreMetaTrigger(uint64_t tag, uint64_t pc, unsigned set)
{
    static_assert(Sets && implicitMetaBits(Sets) <= 10,
                  "Meta key recovery requires at most ten implicit bits");
    const auto high = tag << implicitMetaBits(Sets);
    const uint64_t mask = (1ULL << implicitMetaBits(Sets)) - 1;
    return high | ((set ^ metaHash(pc, high)) & mask);
}

// Fixed-capacity set-associative tables with tree PLRU. Context is additional
// gem5 state: RTL instantiates the tables per hart. Meta manages RRIP
// separately from this generic table's PLRU state.
template <class T, unsigned Sets, unsigned Ways> struct Table
{
    template <class E> using Rows = std::conditional_t<Sets != 0,
        std::array<E, Sets>, std::vector<E>>;
    Rows<std::array<T, Ways>> data{};
    Rows<lldp::PLRU<Ways>> replacement{};
    Rows<uint64_t> setAccesses{}, setEvictions{};
    Rows<uint64_t> reportedAccesses{}, reportedEvictions{};
    explicit Table(unsigned sets = Sets)
    {
        if constexpr (!Sets) {
            data.resize(sets);
            replacement.resize(sets);
            setAccesses.resize(sets);
            setEvictions.resize(sets);
            reportedAccesses.resize(sets);
            reportedEvictions.resize(sets);
        }
    }
    template <class Match> T &access(unsigned set, Match match, bool &hit,
                                     bool touchOnMiss = true)
    {
        ++setAccesses[set];
        unsigned way = 0;
        hit = false;
        for (; way < Ways; ++way) {
            if (data[set][way].valid && match(data[set][way])) {
                hit = true;
                break;
            }
        }
        if (!hit) {
            way = replacement[set].victim();
            for (unsigned i = 0; i < Ways; ++i)
                if (!data[set][i].valid) { way = i; break; }
            if (touchOnMiss && data[set][way].valid)
                ++setEvictions[set];
        }
        if (hit || touchOnMiss)
            replacement[set].touch(way);
        return data[set][way];
    }
};

struct PCEntry
{
    bool valid{false};
    uint64_t pc{0};
    int context{-1};
    uint8_t roles{0}; // 1: LLDP producer, 2: LLDP consumer
    uint8_t kind{2}; // Diagnostic only: 0 integer, 1 FP, 2 unclassified.
};
// The low PC bits are implicit in the containing set. Sample and Meta retain
// full PC identities; their placement uses another key.
struct IndexedPCEntry
{
    bool valid{false};
    uint32_t pcTag{0};
    int context{-1};
    uint8_t roles{0};
    uint8_t kind{2};
};
struct Filter : IndexedPCEntry
{
    uint64_t last{0};
    uint8_t count{0}, epoch{0};
};
struct Sample : PCEntry
{
    uint64_t baseTag{0}, target{0};
    uint8_t matches{0};
};
struct Recorder : IndexedPCEntry
{
    uint64_t trigger{0};
    std::vector<uint64_t> lines;
};
struct Record : PCEntry
{
    uint64_t trigger{0};
    std::vector<uint64_t> lines;
};
struct Confidence
{
    bool valid{false};
    uint32_t pcTag{0};
    int context{-1};
    uint16_t generation{0};
    uint8_t issue{32}, meta{32};
    bool dependent{false};
    uint8_t usefulness{32}, timeliness{32}, sentEvidence{0};
};

// Confidence placement is a hash, not a reversible set index. Callers that
// only have a physical slot (for example a replacement callback) must use the
// set and way directly and recompute this hash for each owner's PC.
constexpr unsigned CONFIDENCE_SETS = 64;
constexpr unsigned CONFIDENCE_WAYS = 4;

constexpr unsigned
confidenceSetForHash(uint64_t hash)
{
    return (hash ^ (hash >> 7)) & (CONFIDENCE_SETS - 1);
}

// A probe bonus is valid only while the exact confidence slot that created
// the probe still exists. The set is implicit in the PC hash; way and
// generation reject a slot that was replaced and later reallocated to the
// same PC.
struct ConfidenceRef
{
    uint16_t generation{0};
    uint8_t way{0};
    bool valid{false};

    bool operator==(const ConfidenceRef &other) const
    {
        return valid == other.valid && way == other.way &&
            generation == other.generation;
    }

    bool matchesPhysical(uint64_t hash, unsigned set, unsigned slotWay) const
    {
        return valid && way < CONFIDENCE_WAYS && way == slotWay &&
            confidenceSetForHash(hash) == set;
    }
};

inline bool
invalidateConfidenceRef(ConfidenceRef &ref, uint64_t hash, unsigned set,
                        unsigned slotWay)
{
    if (!ref.matchesPhysical(hash, set, slotWay))
        return false;
    ref.valid = false;
    return true;
}

struct ConfidenceUpdate
{
    Confidence before;
    Confidence after;
    uint8_t way{0};
    bool confidenceHit{false};
    bool identityMatch{false};
    bool bonusApplied{false};
    bool recovered{false};
};

constexpr unsigned MAX_REPLAY_DEGREE = 12;
constexpr unsigned L1D_REPLAY_LIMIT = 4;
constexpr unsigned L2_REPLAY_LIMIT = 8;

enum class ReplayGate : uint8_t
{
    Allowed,
    IssueProbe,
    IssueBlocked,
    Paused,
};

constexpr unsigned
dynamicReplayDegree(const Confidence &confidence)
{
    if (confidence.sentEvidence < 4)
        return 4;
    if (confidence.usefulness < 24)
        return 2;
    if (confidence.usefulness < 40)
        return 4;
    if (confidence.usefulness < 52)
        return 8;
    return confidence.sentEvidence < 8 ? 8 : 12;
}

constexpr unsigned
replayDegree(const Confidence &confidence,
             ReplayGate gate = ReplayGate::Allowed,
             unsigned globalLimit = MAX_REPLAY_DEGREE)
{
    if (gate == ReplayGate::Paused || gate == ReplayGate::IssueBlocked)
        return 0;
    const unsigned local = gate == ReplayGate::IssueProbe ?
        1 : dynamicReplayDegree(confidence);
    return std::min(local, globalLimit);
}

constexpr unsigned
issueCharge(unsigned count)
{
    return (count * 25 + 99) / 100;
}

constexpr unsigned
metaCharge(unsigned count)
{
    return (count * 40 + 99) / 100;
}

struct Replay : Record
{
    RecordRef reference;
    ConfidenceRef confidenceRef;
    Confidence confidence;
    ReplayGate gate{ReplayGate::Allowed};
    uint8_t degree{0};
};

constexpr bool
probeBonusEligible(bool issueProbe, bool sent, bool firstTerminal,
                   bool timely, bool validRecord)
{
    return issueProbe && sent && firstTerminal && timely && validRecord;
}

// Recovery success is a demand-read observation, not merely any timely
// access that happens to hit the prefetched line.
constexpr bool
recoveryTimelyRead(bool timely, bool demandRead, bool validRecord,
                   bool validConfidence)
{
    return timely && demandRead && validRecord && validConfidence;
}

enum class ReplayTarget : uint8_t { None, L1D, L2 };

constexpr ReplayTarget
replayTarget(unsigned admitted, unsigned degree,
             unsigned l1dLimit = L1D_REPLAY_LIMIT,
             unsigned l2Limit = L2_REPLAY_LIMIT)
{
    const unsigned limit = std::min(degree, l1dLimit + l2Limit);
    if (admitted >= limit)
        return ReplayTarget::None;
    return admitted < l1dLimit ? ReplayTarget::L1D : ReplayTarget::L2;
}

enum class ReplayDisposition : uint8_t
{
    NotChecked,
    Trigger,
    Duplicate,
    Filtered,
    Rejected,
    Admitted,
};

struct ReplayDecision
{
    uint64_t line{0};
    uint8_t originalPosition{0};
    uint8_t untriggeredPosition{0};
    uint8_t filteredPosition{0};
    uint8_t admissionPosition{0};
    ReplayDisposition disposition{ReplayDisposition::NotChecked};
    ReplayTarget target{ReplayTarget::None};
};

// Process one record in original order. Locally known duplicates are removed
// before visible() can inspect cache state, and only successful admission
// consumes Degree or changes the L1D/L2 target.
template <class Visible, class Admit, class Observe>
unsigned
planReplay(const std::vector<uint64_t> &lines, uint64_t trigger,
           unsigned degree, unsigned l1dLimit, unsigned l2Limit,
           Visible visible, Admit admit, Observe observe)
{
    const unsigned limit = std::min(degree, l1dLimit + l2Limit);
    unsigned untriggered = 0;
    unsigned filtered = 0;
    unsigned admitted = 0;
    for (std::size_t position = 0; position < lines.size(); ++position) {
        ReplayDecision decision;
        decision.line = lines[position];
        decision.originalPosition = position + 1;
        if (admitted >= limit) {
            observe(decision);
            continue;
        }
        if (decision.line == trigger) {
            decision.disposition = ReplayDisposition::Trigger;
            observe(decision);
            continue;
        }
        decision.untriggeredPosition = ++untriggered;
        bool duplicate = false;
        for (std::size_t earlier = 0; earlier < position; ++earlier)
            if (lines[earlier] != trigger &&
                lines[earlier] == decision.line) {
                duplicate = true;
                break;
            }
        if (duplicate) {
            decision.disposition = ReplayDisposition::Duplicate;
            observe(decision);
            continue;
        }
        if (!visible(decision)) {
            decision.disposition = ReplayDisposition::Filtered;
            observe(decision);
            continue;
        }
        decision.filteredPosition = ++filtered;
        decision.target = replayTarget(admitted, degree, l1dLimit, l2Limit);
        decision.admissionPosition = admitted + 1;
        if (!admit(decision)) {
            decision.admissionPosition = 0;
            decision.disposition = ReplayDisposition::Rejected;
            observe(decision);
            continue;
        }
        ++admitted;
        decision.disposition = ReplayDisposition::Admitted;
        observe(decision);
    }
    return admitted;
}

struct MetaEntry
{
    uint64_t triggerTag{0};
    uint32_t pc{0};
    int context{-1};
    MetaPoolRef payload;
    RecordState recordState;
    uint8_t roles{0}, kind{2}, rrpv{0};
};

template <class Entry> bool entryValid(const Entry &entry)
{ return entry.valid; }

inline bool entryValid(const MetaEntry &entry)
{ return entry.payload.valid(); }

// Meta has its own RRIP in each entry, without a second PLRU array or an
// unused per-entry vector. Observation counters remain gem5-only state.
template <unsigned Ways> struct MetaTable
{
    std::vector<std::array<MetaEntry, Ways>> data;
    std::vector<uint64_t> setAccesses, setEvictions;
    std::vector<uint64_t> reportedAccesses, reportedEvictions;
    explicit MetaTable(unsigned sets)
        : data(sets), setAccesses(sets), setEvictions(sets),
          reportedAccesses(sets), reportedEvictions(sets)
    {}
};

struct Counters
{
    uint64_t trains{0}, filterHits{0}, samplerHits{0}, pairs{0};
    uint64_t records{0}, replacements{0}, metaHits{0}, metaBlocked{0};
    uint64_t issueBlocked{0}, issueProbes{0}, metaProbes{0};
    uint64_t recordRefreshes{0};
    uint64_t staleFeedback{0}, generationWraps{0};
    uint64_t confidenceGenerationWraps{0};
    uint64_t sameLine{0};
    uint64_t crossLine{0}, crossLineTrained{0}, samplerWrites{0};
    uint64_t encodableRecords{0}, installedLines{0}, encodableLines{0};
    uint64_t rripAges{0}, replacementPromotions{0};
    uint64_t qualityReads{0};
    uint64_t bypassPairs{0}, samplerWriteSkips{0};
    uint64_t rolelessTrials{0}, rolelessProtected{0}, rolelessRestored{0},
        rolelessSampled{0}, rolelessSkipped{0};
    std::array<uint64_t, 12> installsByKind{}, evictionsByKind{}, probesByKind{};
};

class Engine
{
  public:
    static constexpr unsigned FILTER_SETS = 32;
    static constexpr unsigned FILTER_WAYS = 8;
    static constexpr unsigned SAMPLER_SETS = 32;
    static constexpr unsigned SAMPLER_WAYS = 8;
    static constexpr unsigned RECORDER_SETS = 16;
    static constexpr unsigned RECORDER_WAYS = 2;
    static constexpr unsigned ROLE_SETS = 256;
    static constexpr unsigned ROLE_WAYS = 1;
    static constexpr unsigned CONF_SETS = CONFIDENCE_SETS;
    static constexpr unsigned CONF_WAYS = CONFIDENCE_WAYS;
    // hashPC already folds the low PC bits into bits 13 and above.
    // XORing those back cancels the variation within a fetch block.
    static constexpr unsigned confidenceSet(uint64_t hash)
    {
        return confidenceSetForHash(hash);
    }
    static constexpr unsigned META_WAYS = 16;
    static constexpr unsigned META_SETS = 1536;
    static constexpr unsigned META_ENTRIES = META_SETS * META_WAYS;
    static constexpr unsigned COMPACT_SLOTS = 18432;
    static constexpr unsigned FULL_SLOTS = 4608;

  private:
    Table<IndexedPCEntry, ROLE_SETS, ROLE_WAYS> roleTable;
    Table<Filter, FILTER_SETS, FILTER_WAYS> filter;
    Table<Sample, SAMPLER_SETS, SAMPLER_WAYS> sampler;
    Table<Recorder, RECORDER_SETS, RECORDER_WAYS> recorder;
    MetaTable<META_WAYS> meta;
    Table<Confidence, CONF_SETS, CONF_WAYS> confidence;
    unsigned issueProbe{0}, metaProbe{0};
    uint8_t rolelessProbe{0};
    const unsigned maxLength;
    RecordPools pools;
    std::function<void(unsigned)> invalidateSlot;
    std::function<void(unsigned, unsigned)> invalidateConfidence;

    template <class Entry> unsigned recordClass(const Entry &record) const
    { return unsigned(record.kind) * 4 + record.roles; }

    unsigned slot(unsigned set, const MetaEntry &entry) const
    { return set * META_WAYS + (&entry - meta.data[set].data()); }

    RecordState *state(RecordRef reference)
    {
        if (reference.bits == 0xffffffff)
            return nullptr;
        const auto index = reference.slot();
        if (index >= META_ENTRIES)
            return nullptr;
        auto &entry = meta.data[index / META_WAYS][index % META_WAYS];
        if (!entryValid(entry) ||
            entry.recordState.generation() != reference.generation())
            return nullptr;
        return &entry.recordState;
    }

    Confidence &conf(uint64_t pc, int context, bool *hitOut = nullptr,
                     unsigned *wayOut = nullptr)
    {
        bool hit;
        const auto tag = indexTag<CONF_SETS>(pc);
        const auto set = confidenceSet(pc);
        auto &c = confidence.access(set,
            [=](const auto &e) {
                return e.pcTag == tag && e.context == context;
            }, hit);
        const unsigned way = &c - confidence.data[set].data();
        if (!hit) {
            if (c.generation == 0xffff) {
                ++counters.confidenceGenerationWraps;
                if (!invalidateConfidence)
                    throw std::overflow_error(
                        "TP confidence generation wrap requires owner invalidation");
                invalidateConfidence(set, way);
            }
            const uint16_t nextGeneration = c.generation == 0xffff ?
                uint16_t(0) : c.generation ? uint16_t(c.generation + 1) :
                uint16_t(1);
            c = {};
            c.valid = true;
            c.pcTag = tag;
            c.context = context;
            c.generation = nextGeneration;
            for (const auto &entry : roleTable.data[pc & (ROLE_SETS - 1)])
                if (entry.valid && entry.pcTag == indexTag<ROLE_SETS>(pc) &&
                    entry.context == context)
                    c.dependent = entry.roles != 0;
        }
        if (hitOut)
            *hitOut = hit;
        if (wayOut)
            *wayOut = way;
        return c;
    }
    unsigned metaSet(uint64_t pc, uint64_t trigger) const
    {
        return metaHash(pc, trigger) % meta.data.size();
    }

    Record completedRecord(const MetaEntry &entry, uint64_t trigger) const
    {
        Record result;
        result.valid = entryValid(entry);
        result.pc = entry.pc;
        result.context = entry.context;
        result.roles = entry.roles;
        result.kind = entry.kind;
        result.trigger = trigger;
        result.lines = pools.load(entry.payload.reference(), trigger);
        return result;
    }
    MetaEntry &accessMeta(uint64_t pc, int context, uint64_t trigger,
                       bool &hit, bool allocate)
    {
        const auto set = metaSet(pc, trigger);
        auto match = [=](const auto &e) {
            return e.pc == pc && e.context == context &&
                e.triggerTag == metaTriggerTag<META_SETS>(trigger);
        };
        ++meta.setAccesses[set];
        unsigned way = 0;
        hit = false;
        for (; way < META_WAYS; ++way) {
            if (entryValid(meta.data[set][way]) && match(meta.data[set][way])) {
                hit = true;
                break;
            }
        }
        if (!hit) {
            way = 0;
            bool invalid = false;
            for (unsigned w = 0; w < META_WAYS; ++w) {
                if (!entryValid(meta.data[set][w])) {
                    way = w;
                    invalid = true;
                    break;
                }
            }
            if (!invalid && allocate) {
                for (;;) {
                    for (way = 0; way < META_WAYS; ++way)
                        if (meta.data[set][way].rrpv == 3)
                            break;
                    if (way != META_WAYS)
                        break;
                    for (auto &entry : meta.data[set])
                        ++entry.rrpv;
                    ++counters.rripAges;
                }
            }
            if (allocate && entryValid(meta.data[set][way])) {
                ++meta.setEvictions[set];
                ++counters.evictionsByKind[recordClass(meta.data[set][way])];
            }
        }
        return meta.data[set][way];
    }

    void install(const Record &record)
    {
        auto &c = conf(record.pc, record.context);
        const bool blocked = c.meta < 32 && (++metaProbe & 63);
        if (blocked) {
            ++counters.metaBlocked;
            return;
        }
        if (c.meta < 32)
            ++counters.metaProbes;
        bool hit;
        auto &dst = accessMeta(record.pc, record.context, record.trigger,
                               hit, true);
        const auto set = metaSet(record.pc, record.trigger);
        const auto index = slot(set, dst);
        auto reference = dst.payload.reference();
        const bool same = hit &&
            pools.load(reference, record.trigger) == record.lines;
        if (!pools.store(reference, record.trigger, record.lines)) {
            // Pool exhaustion retains the victim. Keep RRIP aging from the
            // attempted lookup, but do not count an actual eviction.
            if (!hit && entryValid(dst)) {
                --meta.setEvictions[set];
                --counters.evictionsByKind[recordClass(dst)];
            }
            return;
        }
        dst.payload = MetaPoolRef(reference);
        auto &s = dst.recordState;
        if (same) {
            ++counters.recordRefreshes;
        } else {
            if (s.generation() == 0x7fff) {
                ++counters.generationWraps;
                if (!invalidateSlot)
                    throw std::overflow_error(
                        "TP generation wrap requires owner invalidation");
                invalidateSlot(index);
            }
            s.renew();
            dst.rrpv = 2;
        }
        dst.pc = record.pc;
        dst.context = record.context;
        dst.roles = record.roles;
        dst.kind = record.kind;
        dst.triggerTag = metaTriggerTag<META_SETS>(record.trigger);
        ++counters.records;
        ++counters.installsByKind[recordClass(record)];
        counters.installedLines += record.lines.size();
        const bool encodable = std::all_of(
            record.lines.begin(), record.lines.end(), [&](uint64_t line) {
                return line >= record.trigger ?
                    line - record.trigger <= 32767 :
                    record.trigger - line <= 32768;
            });
        if (encodable) {
            ++counters.encodableRecords;
            counters.encodableLines += record.lines.size();
        }
    }
    void recordPair(uint64_t pc, int context, uint64_t base, uint64_t target,
                    uint8_t roles, uint8_t kind)
    {
        bool hit;
        const unsigned set = pc & (RECORDER_SETS - 1);
        const auto tag = indexTag<RECORDER_SETS>(pc);
        auto &r = recorder.access(set, [=](const auto &e) {
            return e.pcTag == tag && e.context == context;
        }, hit);
        const auto completed = [&] {
            Record result;
            result.valid = r.valid;
            result.pc = restoreIndexTag<RECORDER_SETS>(r.pcTag, set);
            result.context = r.context;
            result.roles = r.roles;
            result.kind = r.kind;
            result.trigger = r.trigger;
            result.lines = r.lines;
            return result;
        };
        if (!hit) {
            if (r.valid && r.lines.size() > 8) {
                install(completed());
                ++counters.replacements;
            }
            r = {};
            r.valid = true;
            r.pcTag = tag;
            r.context = context;
            r.roles = roles;
            r.kind = kind;
            r.trigger = base;
            r.lines = {target};
            return;
        }
        r.roles |= roles;
        const bool addBase = std::find(r.lines.begin(), r.lines.end(), base) == r.lines.end();
        const bool addTarget = std::find(r.lines.begin(), r.lines.end(), target) == r.lines.end();
        const bool chainFull = addBase && addTarget && r.lines.size() == maxLength - 1;
        if (addBase && r.lines.size() < maxLength)
            r.lines.push_back(base);
        if (addTarget && r.lines.size() < maxLength)
            r.lines.push_back(target);
        if (r.lines.size() == maxLength) {
            install(completed());
            if (chainFull) {
                r.trigger = base;
                r.lines = {target};
            } else {
                r = {};
            }
        }
    }

  public:
    Counters counters;
    explicit Engine(unsigned length = 12)
        : meta(META_SETS), maxLength(length),
          pools(length, COMPACT_SLOTS, FULL_SLOTS)
    {
        static_assert(COMPACT_SLOTS < MetaPoolRef::Invalid &&
                      FULL_SLOTS < MetaPoolRef::Invalid);
        if (length < 9 || length > 16)
            throw std::invalid_argument("Invalid TP record length");
    }

    const RecordPools &recordPools() const { return pools; }
    unsigned samplerSets() const { return sampler.data.size(); }

    void setInvalidationHandler(std::function<void(unsigned)> handler)
    { invalidateSlot = std::move(handler); }

    void setConfidenceInvalidationHandler(
        std::function<void(unsigned, unsigned)> handler)
    { invalidateConfidence = std::move(handler); }

    std::optional<RecordState> inspect(RecordRef reference)
    {
        auto *s = state(reference);
        return s ? std::optional<RecordState>(*s) : std::nullopt;
    }

    std::optional<unsigned> replacementPriority(RecordRef reference)
    {
        if (!state(reference))
            return std::nullopt;
        const auto index = reference.slot();
        return meta.data[index / META_WAYS][index % META_WAYS].rrpv;
    }

    bool feedback(RecordRef reference, FeedbackKind kind)
    {
        auto *s = state(reference);
        if (!s) {
            ++counters.staleFeedback;
            return false;
        }
        const auto index = reference.slot();
        meta.data[index / META_WAYS][index % META_WAYS].rrpv =
            kind == FeedbackKind::Timely ? 0 :
            kind == FeedbackKind::Unused ? 3 : 1;
        if (kind == FeedbackKind::Timely)
            ++counters.replacementPromotions;
        return true;
    }

    // Expose observations, without changing table lookup or replacement.
    template <class Visitor> void visitTables(Visitor visitor)
    {
        visitor(0, roleTable);
        visitor(1, filter);
        visitor(2, sampler);
        visitor(3, recorder);
        visitor(4, meta);
        visitor(5, confidence);
    }

    void mark(uint64_t actualPC, int context, uint8_t roles)
    {
        const auto pc = hashPC(actualPC);
        const auto tag = indexTag<ROLE_SETS>(pc);
        bool hit;
        auto &r = roleTable.access(pc & (ROLE_SETS - 1),
            [=](const auto &e) {
                return e.pcTag == tag && e.context == context;
            }, hit);
        if (!hit) {
            r = {};
            r.valid = true;
            r.pcTag = tag;
            r.context = context;
        }
        r.roles |= roles;
        if (roles)
            conf(pc, context).dependent = true;
    }
    uint8_t roles(uint64_t actualPC, int context) const
    {
        const auto pc = hashPC(actualPC);
        for (const auto &e : roleTable.data[pc & (ROLE_SETS - 1)])
            if (e.valid && e.pcTag == indexTag<ROLE_SETS>(pc) &&
                e.context == context)
                return e.roles;
        return 0;
    }

    // Read a hashed key, without changing replacement state or allocating.
    std::optional<Confidence> confidenceForHash(uint64_t pc, int context,
                                               bool countAccess = true)
    {
        const auto set = confidenceSet(pc);
        if (countAccess)
            ++confidence.setAccesses[set];
        for (const auto &entry : confidence.data[set])
            if (entry.valid && entry.pcTag == indexTag<CONF_SETS>(pc) &&
                entry.context == context)
                return entry;
        return std::nullopt;
    }

    // Scores are bounded evidence, not accuracy percentages. Charge actual
    // sends; reward one load hit and, separately, first-load readiness.
    ConfidenceUpdate outcome(uint64_t pc, int context, unsigned credit)
    {
        ConfidenceUpdate update;
        bool hit;
        unsigned way;
        auto &c = conf(pc, context, &hit, &way);
        update.before = c;
        update.confidenceHit = hit;
        update.way = way;
        if (credit & OutcomeState::Send) {
            c.usefulness -= c.usefulness != 0;
            c.timeliness -= c.timeliness != 0;
            c.sentEvidence = std::min<unsigned>(15, c.sentEvidence + 1);
        }
        if (credit & OutcomeState::Useful)
            c.usefulness = std::min<unsigned>(63, c.usefulness + 2);
        if (credit & OutcomeState::Timely)
            c.timeliness = std::min<unsigned>(63, c.timeliness + 2);
        update.after = c;
        return update;
    }

    // Observation only: no PLRU, confidence, training or counter updates.
    std::optional<Record> peek(uint64_t actualPC, int context, uint64_t line) const
    {
        const auto pc = hashPC(actualPC);
        for (const auto &entry : meta.data[metaSet(pc, line)])
            if (entryValid(entry) && entry.pc == pc && entry.context == context &&
                entry.triggerTag == metaTriggerTag<META_SETS>(line))
            {
                return completedRecord(entry, line);
            }
        return std::nullopt;
    }

    // Query existing Meta only. No Filter/Sampler/Recorder or training epoch
    // updates; admission and candidate feedback remain the normal TP policy.
    std::optional<Replay>
    query(uint64_t actualPC, int context, uint64_t line)
    {
        const auto pc = hashPC(actualPC);
        const auto role = roles(actualPC, context);
        bool hit;
        auto &m = accessMeta(pc, context, line, hit, false);
        std::optional<Replay> output;
        if (hit) {
            ++counters.metaHits;
            unsigned confidenceWay;
            auto &c = conf(pc, context, nullptr, &confidenceWay);
            const Confidence snapshot = c;
            const auto index = slot(metaSet(pc, line), m);
            const auto &s = m.recordState;
            const bool low = snapshot.issue < 32;
            const bool probe = low && !(++issueProbe & 63);
            if (!low || probe) {
                output.emplace();
                static_cast<Record &>(*output) = completedRecord(m, line);
                output->reference = RecordRef(index, s.generation());
                output->confidenceRef = {c.generation,
                    uint8_t(confidenceWay), true};
                output->confidence = snapshot;
                output->gate = low ? ReplayGate::IssueProbe :
                                     ReplayGate::Allowed;
                output->degree = replayDegree(snapshot, output->gate);
                output->roles |= role;
                if (low)
                    ++counters.issueProbes;
            } else {
                ++counters.issueBlocked;
            }
        }
        return output;
    }

    // Line addresses in and out; byte offsets are irrelevant to TP.
    std::optional<Replay>
    observe(uint64_t actualPC, int context, uint64_t line,
            uint8_t kind = 2, bool sampleRolelessHit = false)
    {
        const auto pc = hashPC(actualPC);
        const auto role = roles(actualPC, context);
        ++counters.trains;
        auto output = query(actualPC, context, line);
        // This gate skips training only. Every access can replay Meta.
        if (sampleRolelessHit && !role) {
            ++counters.rolelessTrials;
            const auto evidence = confidenceForHash(pc, context);
            if (evidence && evidence->sentEvidence >= 8 &&
                evidence->timeliness >= 40) {
                ++counters.rolelessProtected;
            } else if (evidence && evidence->sentEvidence >= 3 &&
                       evidence->timeliness >= 34) {
                ++counters.rolelessRestored;
            } else {
                rolelessProbe = (rolelessProbe + 1) & 7;
                if (rolelessProbe) {
                    ++counters.rolelessSkipped;
                    return output;
                }
                ++counters.rolelessSampled;
            }
        }
        bool hit;
        const auto tag = indexTag<FILTER_SETS>(pc);
        auto &f = filter.access(placementPC(pc) & (FILTER_SETS - 1),
            [=](const auto &e) {
                return e.pcTag == tag && e.context == context;
            }, hit);
        const uint8_t epoch = (counters.trains / 32768) & 15;
        if (!hit) {
            f = {};
            f.valid = true;
            f.pcTag = tag;
            f.context = context;
            f.last = line;
            f.epoch = epoch;
            f.roles = role;
            f.kind = kind;
            return output;
        }
        ++counters.filterHits;
        const uint64_t base = f.last;
        const uint8_t count = f.epoch == epoch ? f.count : f.count >> 1;
        f.last = line;
        f.count = std::min<unsigned>(63, count + 1);
        f.epoch = epoch;
        f.roles |= role;
        f.kind = kind;
        if (base == line) {
            ++counters.sameLine;
        } else {
            ++counters.crossLine;
        }
        if (base != line)
            ++counters.crossLineTrained;
        ++counters.qualityReads;
        const auto hint = confidenceForHash(pc, context);
        if (hint && hint->sentEvidence >= 12 && hint->usefulness >= 56 &&
            hint->timeliness >= 40) {
            ++counters.pairs;
            ++counters.bypassPairs;
            recordPair(pc, context, base, line, f.roles, f.kind);
            return output;
        }
        const auto baseTag = indexTag<SAMPLER_SETS>(base);
        auto &s = sampler.access(base & (SAMPLER_SETS - 1),
            [=](const auto &e) {
                return e.baseTag == baseTag && e.context == context;
            }, hit);
        const bool matches = hit && s.target == line && s.pc == pc;
        const bool record = hit && (matches || s.matches);
        if (hit)
            ++counters.samplerHits;
        if (record || count >= 31) {
            ++counters.pairs;
            recordPair(pc, context, base, line, f.roles, f.kind);
        }
        if (!hit || record || count >= 31) {
            // Keep the lookup, replacement touch and Recorder input. Only
            // suppress a write when every Sample field would stay unchanged.
            if (matches && s.matches == 7 && s.roles == f.roles && s.kind == 2) {
                ++counters.samplerWriteSkips;
                return output;
            }
            ++counters.samplerWrites;
            const uint8_t matchCount = !hit ? 0 : matches ?
                std::min<unsigned>(7, s.matches + 1) :
                s.target != line && s.matches ? s.matches - 1 : s.matches;
            s = {};
            s.valid = true;
            s.baseTag = baseTag;
            s.target = line;
            s.pc = pc;
            s.context = context;
            s.matches = matchCount;
            s.roles = f.roles;
        }
        return output;
    }
    // RTL charges a group when it leaves the data queue. The gem5 adapter
    // charges accepted queue entries; later useful/late feedback rewards PCs.
    ConfidenceUpdate issued(uint64_t actualPC, int context, unsigned count)
    {
        ConfidenceUpdate update;
        bool hit;
        unsigned way;
        auto &c = conf(hashPC(actualPC), context, &hit, &way);
        update.before = c;
        update.confidenceHit = hit;
        update.way = way;
        const unsigned issuePenalty = issueCharge(count);
        const unsigned metaPenalty = metaCharge(count);
        c.issue = c.issue > issuePenalty ? c.issue - issuePenalty : 0;
        c.meta = c.meta > metaPenalty ? c.meta - metaPenalty : 0;
        update.after = c;
        return update;
    }

    std::optional<ConfidenceUpdate>
    chargeAccepted(uint64_t actualPC, int context, unsigned accepted)
    {
        if (!accepted)
            return std::nullopt;
        return issued(actualPC, context, accepted);
    }
    ConfidenceUpdate useful(uint64_t actualPC, int context, bool late = false,
                            bool probeBonus = false,
                            const ConfidenceRef &expected = {})
    {
        ConfidenceUpdate update;
        bool hit;
        unsigned way;
        auto &c = conf(hashPC(actualPC), context, &hit, &way);
        update.before = c;
        update.confidenceHit = hit;
        update.way = way;
        update.identityMatch = hit && expected.valid && way == expected.way &&
            c.generation == expected.generation;
        c.issue = std::min<unsigned>(63, c.issue + 1);
        if (!late)
            c.meta = std::min<unsigned>(63, c.meta + 1);
        if (probeBonus && !late && update.identityMatch && c.issue < 32) {
            ++c.issue;
            update.bonusApplied = true;
            update.recovered = c.issue == 32;
        }
        update.after = c;
        return update;
    }
};
} // namespace gem5::prefetch::temporal
#endif
