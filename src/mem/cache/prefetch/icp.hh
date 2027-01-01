// Instruction-correlation prefetching (Li et al., ISCA 2026).
#ifndef __MEM_CACHE_PREFETCH_ICP_HH__
#define __MEM_CACHE_PREFETCH_ICP_HH__

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace gem5::prefetch::icp
{

using Word = uint64_t;

enum class Op : uint8_t
{
    Unsupported, Load, Add, Sub, Shl, Shr, Sar, And, Or, Xor,
    Sh1Add, Sh2Add, Sh3Add
};

struct Operation
{
    Op op = Op::Unsupported;
    Word imm = 0;
    bool word = false;
    bool unsignedWord = false;
    bool reverse = false;
    bool external = false;
    bool same = false;

    Word apply(Word value, Word other) const;
};

struct Load
{
    uint8_t bytes = 0;
    bool sign = false;
    std::optional<Word> extract(const uint8_t *line, unsigned offset) const;
};

// Each input is an integer register tag at retirement, or zero for x0.
// The decoder supplies only operations with scalar address semantics.
struct Instruction
{
    Word pc = 0;
    Operation operation;
    Load load;
    unsigned dest = 0;
    std::array<unsigned, 2> src{};
    std::array<Word, 2> values{};
    bool binary = false;
    bool floatLeaf = false;
};

struct Prediction
{
    Word pc, address;
    unsigned latency, level;
    unsigned offset = 0;
    unsigned hops = 0;
};

enum Event
{
    SamplesL1, SamplesL2, Epochs, Trees, Correlations, SourceUpdates,
    SourceMisses, DemandMatches, PrefetchMatches, Extracted, Candidates,
    Duplicate, Overflow, SubmittedL1, SubmittedL2, SubmittedL3, Filtered,
    Feedback, Existing, Continuations, HitMatches, SkippedIndirect,
    SkippedSpatial, RestrictedScans, TrimmedExtensions, Sparse,
    FloatLeaves, DenseOffsets, NumEvents
};

struct Config
{
    unsigned epoch = 2048;
    unsigned minMiss = 4;
    unsigned attempts = 8;
    unsigned degree = 8;
    unsigned paths = 7;
    unsigned minAccuracy = 0;
    bool skipCovered = false;
    unsigned lookahead = 0;
    unsigned destination = 0;
    bool hitReplay = false;
    unsigned pfPolicy = 0;
    unsigned cdpPolicy = 0;
    unsigned demandLevels = 3;
    unsigned minDensity = 0;
    bool floatLeaves = false;
    bool denseIndices = false;
    bool feedbackPrefetchOnly = false;
};

// Count distinct candidate lines per response, including suppressed ones.
// Windows span ROI resets just like the PC tables. No statistics are read.
class DensityGate
{
  public:
    void sample(unsigned threshold);
    bool admit(unsigned count);

  private:
    unsigned accesses = 0, predictions = 0;
    bool open = false;
    static constexpr unsigned Interval = 8192;
};

struct Scan
{
    unsigned mask = 0xff;
    bool extend = true;

    // ICP describes eight words. CDP also runs without ICP on other
    // cache line sizes and must keep its full scan there.
    bool allows(unsigned word, unsigned words) const
    {
        return word < words && (words != 8 || (mask & (1U << word)));
    }
};

// Retain the exact byte offset of an ICP prediction until the corresponding
// prefetch fills. Conflicting or redundant lines may lose their continuation.
class ContinuationTable
{
  public:
    void track(const Prediction &p);
    std::optional<Prediction> take(Word pc, Word line, unsigned level);

  private:
    std::array<Prediction, 64> table{};
    static unsigned slot(Word line) { return ((line >> 6) ^ (line >> 12)) & 63; }
};

// Shadow candidates include suppressed requests. A hit means that a matching
// demand followed the prediction, not that the memory latency was hidden.
class FeedbackFilter
{
  public:
    bool observe(Word pc, Word line);
    bool admit(const Prediction &p, unsigned percent);

  private:
    struct Sample
    {
        Word line = 0, pc = 0;
        unsigned level = 0;
    };
    struct History
    {
        Word pc = 0;
        unsigned level = 0, predictions = 0, hits = 0;
    };
    std::array<Sample, 128> shadow{};
    std::array<History, 32> history{};
    static unsigned index(Word line) { return ((line >> 6) ^ (line >> 13)) & 127; }
    History &entry(Word pc, unsigned level)
    {
        return history[((pc >> 1) ^ (pc >> 7) ^ (level * 11)) & 31];
    }
};

class Engine
{
  public:
    explicit Engine(Config cfg) : config(cfg) {}
    void demand(unsigned level, Word pc, unsigned offset, bool miss,
                bool pfHit);
    // Source values are sampled only for registered external operands.
    bool needsValues(Word pc) const;
    bool detecting() const { return nodeCount != 0; }
    Scan pointerScan(Word pc, unsigned offset, bool prefetched);
    void commit(const Instruction &inst);
    std::vector<Prediction> response(unsigned level, Word pc,
        const uint8_t *line, unsigned offset, bool prefetched,
        unsigned hitBytes = 0);
    std::array<uint64_t, NumEvents> counters{};

  private:
    static constexpr unsigned Top = 8;
    static constexpr unsigned MaxNodes = 16;
    static constexpr unsigned MaxWindow = 128;
    struct Sample
    {
        Word pc = 0;
        unsigned hits = 0, misses = 0, age = 0;
    };
    struct Candidate
    {
        Word pc = 0;
        unsigned attempts = 0;
        bool friendly = false, successor = false;
    };
    struct Selector
    {
        std::array<Sample, 64> samples{};
        std::array<Candidate, 2 * Top> candidates{};
        unsigned time = 0;
        void rank(unsigned minMiss);
        Candidate *find(Word pc);
    };
    struct Node
    {
        Word pc = 0;
        unsigned parent = 0;
        Operation operation;
        Load load;
        bool successor = false;
    };
    struct Edge
    {
        Word pc = 0;
        Operation operation;
        unsigned count = 0;
    };
    struct Row
    {
        Word pc = 0;
        unsigned level = 0;
        bool friendly = false;
        Load load;
        std::array<Edge, 2> children{};
        uint64_t age = 0;
    };
    struct Extractor
    {
        Word pc = 0;
        std::array<uint8_t, 64> freq{};
        unsigned total = 0;
        uint64_t age = 0;
        void observe(unsigned offset);
    };
    struct Source
    {
        Word pc = 0;
        unsigned index = 0;
        Word value = 0;
        bool valid = false, stable = false;
        uint64_t age = 0;
    };

    Config config;
    DensityGate gate;
    std::array<Selector, 2> selectors{};
    std::array<Node, MaxNodes> nodes{};
    std::array<unsigned, 32> producer{};
    std::array<Row, 64> rows{};
    std::array<Extractor, 32> offsets{};
    std::array<Source, 8> sources{};
    uint64_t age = 0;
    unsigned nodeCount = 0, window = 0, treeLevel = 0;
    bool treeFriendly = false;
    void finishTree();
    void record(const Node &from, const Node &to);
    Row *lookup(Word pc, unsigned level);
    void replay(const Row &row, Word value, unsigned depth, bool prefetched,
                unsigned &budget, std::vector<Prediction> &out);
};

} // namespace gem5::prefetch::icp
#endif
