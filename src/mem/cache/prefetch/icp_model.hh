#ifndef __MEM_CACHE_PREFETCH_ICP_MODEL_HH__
#define __MEM_CACHE_PREFETCH_ICP_MODEL_HH__

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace gem5::prefetch
{

class IcpModel
{
  public:
    using Word = uint64_t;
    static constexpr int NoRegister = -1;
    static constexpr unsigned LineBytes = 64;
    static constexpr unsigned CommitCapacity = 8;
    static constexpr unsigned ReplayCapacity = 64;

    enum class Op { Unsupported, Load, Add, Sub, Shl, Shr, Sar, And, Or, Xor };

    struct Instruction
    {
        Op op = Op::Unsupported;
        Word immediate = 0;
        uint8_t loadBytes = 0;
        bool signExtend = false;
        bool wordOp = false;
        bool usesImmediate = false;

        bool operator==(const Instruction &other) const;
    };

    struct Operand
    {
        int reg = NoRegister;
        Word value = 0;
        bool valid = false;
    };

    struct Commit
    {
        Word pc = 0;
        Instruction inst;
        std::array<Operand, 2> src{};
        std::array<int, 4> dest{NoRegister, NoRegister, NoRegister, NoRegister};
        std::array<int, 4> oldDest = dest;
        bool gap = false;
    };

    struct Origin
    {
        int32_t context = 0;
        uint64_t addressSpace = 0;
        bool secure = false;
        bool demand = false;
        unsigned level = 0;
    };

    struct Prediction
    {
        Word target;
        Word pc;
        Origin origin;
    };

    struct Counters
    {
        uint64_t epochs = 0, trees = 0, gaps = 0, unsupported = 0;
        uint64_t limitCommits = 0, limitNodes = 0;
        uint64_t installed = 0, replacements = 0;
        uint64_t demandFills = 0, prefetchFills = 0, aliases = 0;
        uint64_t replays = 0, replayDropped = 0, noConfidence = 0;
        uint64_t candidates = 0;
    } counts;

    IcpModel(unsigned epoch, unsigned top, unsigned missThreshold,
             unsigned attempts);
    void clear();
    void access(unsigned level, Word pc, unsigned offset, bool miss,
                bool pfHit);
    void retire(const Commit &record);
    void fill(Word pc, const uint8_t *line, unsigned offset, unsigned bytes,
              const Origin &origin);
    std::optional<Prediction> stepReplay();
    bool needsTrainingCycle() const { return rebuildCycles != 0; }
    bool needsReplayCycle() const { return !replay.empty(); }
    void stepTraining();
    static unsigned pcTag(Word pc);

  private:
    static constexpr unsigned TableRows = 32;
    static constexpr unsigned TreeNodes = 16;
    static constexpr unsigned TreeCommits = 128;

    struct Sample
    {
        Word pc = 0;
        unsigned hits = 0, misses = 0;
        uint64_t last = 0;
    };

    struct Candidate
    {
        Word pc = 0;
        bool friendly = false, successor = false;
        unsigned attempts = 0;
    };

    struct Level
    {
        std::array<Sample, 4> samples{};
        std::vector<Candidate> candidates;
        unsigned events = 0;
    };

    struct Node
    {
        Word pc = 0;
        Instruction inst;
        unsigned parent = 0, input = 0;
        bool external = false, successor = false, friendly = false;
    };

    struct Producer
    {
        int reg = NoRegister;
        unsigned node = 0;
    };

    struct Edge
    {
        Node to;
        uint8_t level = 0, count = 0;
        uint64_t last = 0;
    };

    struct Row
    {
        Word pc = 0;
        Instruction load;
        std::array<bool, 2> root{};
        std::array<bool, 2> friendly{};
        std::array<Edge, 2> edges{};
        uint64_t last = 0;
    };

    struct OffsetEntry
    {
        Word pc = 0;
        unsigned level = 0;
        uint64_t last = 0;
        std::array<uint8_t, LineBytes> counts{};
    };

    struct Value
    {
        Word pc = 0;
        unsigned operand = 0;
        Word last = 0;
        uint64_t age = 0;
        bool seen = false, confident = false;
    };

    struct Replay
    {
        Node node;
        Word input;
        Origin origin;
        unsigned depth;
    };

    const unsigned epoch, top, missThreshold, attemptLimit;
    std::array<Level, 2> levels{};
    std::array<Row, TableRows> rows{};
    std::array<OffsetEntry, 32> offsets{};
    std::array<Value, 8> values{};
    std::array<Node, TreeNodes> nodes{};
    std::array<Producer, TreeNodes> producers{};
    std::deque<Replay> replay;
    uint64_t age = 0;
    unsigned nodeCount = 0, commitCount = 0, treeLevel = 0, rebuildCycles = 0;
    Candidate *findCandidate(unsigned level, Word pc);
    void endEpoch(Level &level);
    void assignProducer(int reg, int node);
    int findProducer(int reg) const;
    void installTree();
    void installEdge(const Node &from, const Node &to);
    Row *findRow(Word pc);
    Row &allocateRow(Word pc);
    OffsetEntry *findOffsets(Word pc, unsigned level);
    void allocateOffsets(Word pc, unsigned level, bool reset);
    Value *findValue(Word pc, unsigned operand);
    void allocateValue(Word pc, unsigned operand);
    void enqueueEdges(Row &row, Word value, const Origin &origin,
                      unsigned depth);
    static Word compute(const Instruction &inst, Word lhs, Word rhs);
    static Word extend(Word value, unsigned bits);
};

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_ICP_MODEL_HH__
