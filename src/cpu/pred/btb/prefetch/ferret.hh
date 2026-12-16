/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_FERRET_HH__
#define __CPU_PRED_BTB_PREFETCH_FERRET_HH__

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

#ifndef UNIT_TEST
#include "params/FerretBtbPrefetcher.hh"
#include "params/MarkovBtbPrefetcher.hh"

#endif

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

class FerretMarkovPrefetcher : public BaseBtbPrefetcher
{
  public:
    struct CommonConfig
    {
        unsigned pbEntries = 32;
        unsigned pfqEntries = 8;
        unsigned secTagBits = 12;
        unsigned l1ShadowEntries = 32;
        unsigned mbtbLatencyCycles = 3;
    };

    struct ChainConfig
    {
        unsigned entries = 8;
        unsigned maxLen = 14;
    };

    struct TransitionConfig
    {
        unsigned sets = 512;
        unsigned ways = 4;
        unsigned successors = 2;
        unsigned lookback = 4;
        std::string targetLevel = "ubtb";
    };

  protected:
    using PolicyConfig = std::variant<ChainConfig, TransitionConfig>;

    FerretMarkovPrefetcher(const Params &p, const CommonConfig &config,
                          const PolicyConfig &policy);

  private:
    const CommonConfig cfg;
    const PolicyConfig policy;
    const ChainConfig &chainConfig() const
    { return std::get<ChainConfig>(policy); }
    const TransitionConfig &transitionConfig() const
    { return std::get<TransitionConfig>(policy); }
    static bool targetsMbtb(const TransitionConfig &config);

    struct Block
    {
        ThreadID tid = 0;
        uint8_t asid = 0;
        Addr pc = 0;

        bool operator==(const Block &other) const
        {
            return tid == other.tid && asid == other.asid && pc == other.pc;
        }
    };

    struct Request
    {
        Block block;
        uint64_t chainId = 0;
    };

    struct PbSlot
    {
        Request request;
        BTBEntry entry;
        uint64_t readyCycle = 0;
        uint64_t lru = 0;
        bool valid = false;
        bool inflight = false;
    };

    struct ShadowTag
    {
        Block block;
        Addr branchPC = 0;
        uint64_t lru = 0;
        bool valid = false;
    };

    struct AltEntry
    {
        Block branch;
        uint8_t directions = 0;
    };

    struct Chain
    {
        Block root;
        uint64_t id = 0;
        unsigned steps = 0;
    };

    struct MarkovSuccessor
    {
        Addr blockPC = 0;
        uint8_t frequency = 0;
    };

    struct MarkovWay
    {
        bool valid = false;
        ThreadID tid = 0;
        uint8_t asid = 0;
        uint16_t tag = 0;
        uint64_t lru = 0;
        std::vector<MarkovSuccessor> successors;
    };

    struct CommitHistory
    {
        std::deque<Addr> predecessors;
        std::unordered_map<FetchTargetId, uint16_t> ftqAsids;
        std::optional<uint16_t> fullAsid;
        uint8_t asid = 0;
    };

  public:
    bool shouldBypassEarlyFastTrain() const override { return legacyMbtb; }

    uint64_t computeStorageBytes() const override;

    uint64_t computeAuxAdaptationBytes() const override;

    void
    onS1Lookup(ThreadID tid, Addr startAddr, uint8_t asidHash, bool ubtbHit,
               std::vector<BTBEntry> &entries, bool &supplied) override;

    void
    onS3Lookup(ThreadID tid, Addr startAddr, uint8_t asidHash,
               std::vector<BTBEntry> &entries) override;

    void
    onS3PredictionFinalized(ThreadID tid, Addr startAddr, uint8_t asidHash,
                            const FullBTBPrediction &pred,
                            bool ubtbHitAtS1,
                            bool entryIsControlTarget = true) override;

    void tick(ThreadID tid) override;

    void
    onFtqEnqueue(ThreadID tid, FetchTargetId ftqId, Addr,
                 uint16_t fullAsid, const FullBTBPrediction &,
                 bool, bool) override;

    void
    onCommitBlock(ThreadID tid, FetchTargetId ftqId, Addr startPC,
                  uint8_t asidHash,
                  const std::vector<BranchOutcome> &branches) override;

    void
    onSquash(ThreadID tid, FetchTargetId squashFtqId, Addr) override;

    void
    onInvalidateFalseBranch(ThreadID tid, uint8_t asidHash,
                            Addr falseBranchPC) override;

  private:
    static constexpr unsigned KunminghuMbtbEntries = 8192;

    static uint64_t bytesForBits(uint64_t bits);

    uint64_t nowCycle() const;

    static bool sameContext(const Block &a, const Block &b);

    bool covers(const Block &block, Addr branchPC) const;

    bool isMbtbEntry(int source) const;

    bool consumePbSupply(const Block &block);

    static Addr fallThrough(const BTBEntry &entry);

    std::size_t altIndex(const Block &branch) const;

    bool hasAlt(const Block &block, Addr pc) const;

    unsigned secondaryTagBits() const;

    uint16_t secondaryTag(const Block &block) const;

    void touchShadow(const Block &block, Addr branchPC);

    void syncShadow(const Block &block);

    bool isRedundant(const Block &block);

    void completeReadyReads(ThreadID tid, uint64_t now);

    bool matchesPb(const PbSlot &slot, const Block &block) const;

    PbSlot *allocatePbSlot();

    BTBEntry
    selectBranch(const Block &block,
                 const std::vector<BTBEntry> &entries) const;

    bool enqueue(const Block &block, uint64_t chainId, bool initial = false);

    Chain &chainSlot(uint64_t id);

    Chain *findChain(uint64_t id);

    void startChain(const Block &block, const BTBEntry &entry, bool taken);

    void extendChain(const Request &request, const BTBEntry &entry);

    MarkovWay *markovWay(const Block &block, bool allocate);

    void trainMarkov(const Block &predecessor, Addr successor,
                     const BranchOutcome &branch);

    void commitMarkov(const Block &block, FetchTargetId ftqId,
                      const std::vector<BranchOutcome> &branches);

    void triggerMarkov(const Block &block);

    BTBEntry &legacyPayload(const MarkovWay &way, std::size_t successor);

    void insertLegacy(const Block &trigger, const BTBEntry &entry);

    const bool markovMode;
    const bool legacyMbtb;
    std::vector<PbSlot> pb;
    std::vector<ShadowTag> l1Shadow;
    std::vector<AltEntry> altMap;
    std::vector<Chain> chains;
    std::vector<MarkovWay> markovTable;
    std::vector<BTBEntry> legacyPayloads;
    std::deque<Request> pfq;
    std::unordered_map<ThreadID, CommitHistory> commitHistory;
    std::unordered_map<ThreadID, std::pair<Block, uint64_t>> recentPbSupplies;
    std::optional<int> nativeMbtbSource;
    bool observedMbtbLookup = false;
    std::optional<uint64_t> lastMbtbIssueCycle;
    uint64_t nextChainId = 1;
    uint64_t accessCounter = 0;
};

class FerretBtbPrefetcher final : public FerretMarkovPrefetcher
{
  public:
    struct Config : CommonConfig
    {
        ChainConfig chain;
    };

#ifdef UNIT_TEST
    explicit FerretBtbPrefetcher(const Config &config,
                                  unsigned width = 64)
        : FerretMarkovPrefetcher({width}, config, config.chain)
    {}
#else
    explicit FerretBtbPrefetcher(const FerretBtbPrefetcherParams &p);
#endif
};

class MarkovBtbPrefetcher final : public FerretMarkovPrefetcher
{
  public:
    struct Config : CommonConfig
    {
        TransitionConfig transition;
    };

#ifdef UNIT_TEST
    explicit MarkovBtbPrefetcher(const Config &config,
                                  unsigned width = 64)
        : FerretMarkovPrefetcher({width}, config, config.transition)
    {}
#else
    explicit MarkovBtbPrefetcher(const MarkovBtbPrefetcherParams &p);
#endif
};

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_PREFETCH_FERRET_HH__
