#ifndef __MEM_CACHE_PREFETCH_PRISM_LOGIC_HH__
#define __MEM_CACHE_PREFETCH_PRISM_LOGIC_HH__

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace gem5::prefetch
{

// PRISM's control and table logic, independent of cache and packet plumbing.
class PrismLogic
{
  public:
    enum class Source { Markov, Pat };
    using Submit = std::function<bool(uint64_t, Source)>;
    using Resize = std::function<void(unsigned, unsigned)>;

    struct Counts
    {
        uint64_t demands = 0;
        uint64_t failedTraining = 0;
        uint64_t markovReads = 0;
        uint64_t trainingReads = 0;
        uint64_t markovHits = 0;
        uint64_t markovWrites = 0;
        uint64_t recurrent = 0;
        uint64_t filteredWrites = 0;
        uint64_t patReads = 0;
        uint64_t patHits = 0;
        uint64_t patWrites = 0;
        uint64_t frontierSteps = 0;
        uint64_t markovAccepted = 0;
        uint64_t patAccepted = 0;
        uint64_t rejected = 0;
        uint64_t usefulHits = 0;
        uint64_t windows = 0;
        uint64_t grows = 0;
        uint64_t shrinks = 0;
        uint64_t sampledLlcHits = 0;
        uint64_t sampledLlcLoads = 0;
        uint64_t sampledUseful = 0;
        uint64_t sampledAccepted = 0;
        uint64_t sampledFailedTraining = 0;
    };

    static constexpr unsigned MaxMarkovWays = 8;
    static constexpr unsigned MaxPatWays = 2;
    static constexpr unsigned RecordsPerLine = 12;

    PrismLogic(unsigned sets, uint64_t interval, uint64_t window);
    void beginSampling();
    void recordLlcLoad(bool hit);
    void evictL2(uint64_t block);
    void access(uint64_t pc, uint64_t block, bool hit, bool useful,
                const Submit &submit, const Resize &resize);

    const Counts &counts() const { return counters; }
    void resetCounts() { counters = {}; }
    unsigned markovWays() const { return markovAllocation; }
    unsigned patWays() const { return patAllocation; }

  private:
    struct Training
    {
        uint64_t pc = 0;
        uint64_t lastUse = 0;
        std::array<uint64_t, 3> history{};
        unsigned hits = 0;
        unsigned useful = 0;
        unsigned issued = 0;
        unsigned degree = 3;
    };

    struct Correlation
    {
        uint64_t tag = 0;
        uint64_t target = 0;
        uint8_t rrpv = 0;
        bool valid = false;
        bool patUpperSet = false;
    };

    struct Sample
    {
        uint64_t block = 0;
        uint64_t pc = 0;
        uint64_t stamp = 0;
        bool valid = false;
        bool reused = false;
    };

    struct Frontier
    {
        uint64_t key = 0;
        uint64_t next = 0;
        bool valid = false;
    };

    using MetaLine = std::array<Correlation, RecordsPerLine>;
    Correlation *find(MetaLine &line, uint64_t tag);
    Correlation &allocate(MetaLine &line);
    MetaLine &line(std::vector<MetaLine> &table, uint64_t key, unsigned ways);
    void trainSignature(uint64_t trigger, uint64_t pc);
    void trainMarkov(Training &entry, uint64_t block);
    void predictMarkov(Training &entry, uint64_t block, const Submit &submit);
    void processPat(uint64_t pc, uint64_t block, bool failed,
                    const Submit &submit);
    Frontier *findFrontier(uint64_t block);
    void remember(uint64_t block, uint64_t next);
    void sampleDemand(bool useful, const Resize &resize);
    void finishWindow(const Resize &resize);

    const unsigned llcSets;
    const uint64_t interval;
    const uint64_t window;
    unsigned markovAllocation = MaxMarkovWays;
    unsigned patAllocation = 0;

    std::array<std::array<Training, 16>, 32> training{};
    std::vector<MetaLine> markov;
    std::vector<MetaLine> pat;
    std::array<std::array<Sample, RecordsPerLine>, 256> sampler{};
    std::array<uint8_t, 16384> shct{};
    std::array<uint64_t, 8> pcQueue{};
    std::array<std::array<Frontier, 8>, 32> frontier{};
    std::array<unsigned, 32> frontierFifo{};
    uint64_t trainingClock = 0;
    uint64_t samplerClock = 0;
    unsigned issueProbe = 0;
    unsigned trainingProbe = 0;

    bool samplingEnabled = false;
    bool firstSample = true;
    bool sampling = false;
    uint64_t demandCount = 0;
    uint64_t llcHits = 0;
    uint64_t llcLoads = 0;
    uint64_t usefulCount = 0;
    uint64_t queuedCount = 0;
    uint64_t failedCount = 0;
    Counts counters;
};

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_PRISM_LOGIC_HH__
