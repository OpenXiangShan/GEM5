/*
 * Copyright (c) 2004-2005 The Regents of The University of Michigan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Ahead Branch Target Buffer (AheadBTB) Implementation
 *
 * The AheadBTB is a specialized BTB for ahead-pipelined prediction:
 * - Uses previous block PC for memory access, current block PC for tag comparison
 * - Fixed ahead-pipelined stages = 1
 * - N-way set associative organization
 * - MRU (Most Recently Used) replacement policy
 * - Optimized for Ahead BTB use case only
 */

#ifndef __CPU_PRED_BTB_BTB_HH__
#define __CPU_PRED_BTB_BTB_HH__

#include <algorithm>
#include <memory>
#include <queue>
#include <tuple>
#include <vector>

#include "base/types.hh"
#include "cpu/pred/btb/common.hh"

// Conditional includes based on build mode
#ifdef UNIT_TEST
    #include <gmock/gmock.h>
    #include <gtest/gtest.h>
    #include "cpu/pred/btb/test/test_dprintf.hh"
    #include "cpu/pred/btb/timed_base_pred.hh"
#else
    #include "arch/generic/pcstate.hh"
    #include "base/logging.hh"
    #include "config/the_isa.hh"
    #include "debug/BTB.hh"
    #include "debug/BTBStats.hh"
    #include "params/AheadBTB.hh"
    #include "cpu/pred/btb/timed_base_pred.hh"
#endif

namespace gem5
{

namespace branch_prediction
{

namespace btb_pred
{

// Conditional namespace wrapper for testing
#ifdef UNIT_TEST
namespace test {
#endif

class AheadBTB : public TimedBaseBTBPredictor
{
  private:

  public:

#ifdef UNIT_TEST
    // Test constructor - fixed ahead-pipelined configuration
    AheadBTB(unsigned numEntries, unsigned tagBits, unsigned numWays,
             unsigned numDelay, unsigned numThreads = 1);
#else
    // Production constructor
    typedef AheadBTBParams Params;

    AheadBTB(const Params& p);
#endif

    /*
     * BTB Entry with timestamp for MRU replacement
     * Inherits from BTBEntry which contains:
     * - valid: whether this entry is valid
     * - pc: branch instruction address
     * - target: branch target address
     * - size: branch instruction size
     * - isCond/isIndirect/isCall/isReturn: branch type flags
     * - ctr: 2-bit counter for conditional branch prediction
     */
    typedef struct TickedBTBEntry : public BTBEntry
    {
        uint64_t tick;  // timestamp for MRU replacement
        uint8_t asidTag = 0;
        TickedBTBEntry(const BTBEntry &entry, uint64_t tick,
                       uint8_t asid_tag = 0)
            : BTBEntry(entry), tick(tick), asidTag(asid_tag) {}
        TickedBTBEntry() : tick(0), asidTag(0) {}
    }TickedBTBEntry;

    // A BTB set is a vector of entries (ways)
    using BTBSet = std::vector<TickedBTBEntry>;
    using BTBSetIter = typename BTBSet::iterator;
    // MRU heap for each set
    using BTBHeap = std::vector<BTBSetIter>;

#ifdef UNIT_TEST
    unsigned tick{0};
    unsigned getComponentIdx() { return 0; }
    uint64_t curTick() { return tick++; }
#else
    // Production methods
    void tickStart() override;

    void tick() override;
    void commitBranch(const PredictionUpdateContext &context,
                      const BranchOutcome &outcome) override;
    void setTrace() override;
    TraceManager *btbTrace;
#endif

    /*
     * Main prediction function
     * @param startAddr: start address of the fetch block
     * @param history: branch history register
     * @param stagePreds: predictions for each pipeline stage
     * 
     * This function:
     * 1. Looks up BTB entries for the fetch block
     * 2. Updates prediction statistics
     * 3. Fills predictions for each pipeline stage
     */
    void putPCHistory(Addr startAddr, const boost::dynamic_bitset<> &history,
                      std::vector<FullBTBPrediction> &stagePreds) override;

    /** Get prediction BTBMeta
     *  @return Returns the prediction meta
     */
    std::shared_ptr<void> getPredictionMeta(ThreadID tid = 0) override;
#ifdef UNIT_TEST
    void setUsingS3Pred(bool enabled) { usingS3Pred = enabled; }

    const std::vector<BTBEntry> &predictionStorageEntries(ThreadID tid = 0) const
    {
        return threadState(tid).meta->hit_entries;
    }
#endif
    void refreshPredictionMeta(Addr startAddr,
                               const boost::dynamic_bitset<> &history,
                               FullBTBPrediction &pred) override;

    /** Returns whether the last AheadBTB prediction produced any native hit
     *  entries before mixing with uBTB stage-0 output.
     */
    bool lastPredHasEntries(ThreadID tid) const;

    void recoverState(ThreadID tid);

#ifndef UNIT_TEST
    /** Creates a BTB with the given number of entries, number of bits per
     *  tag, and instruction offset amount.
     *  @param numEntries Number of entries for the BTB.
     *  @param tagBits Number of bits for each tag in the BTB.
     *  @param instShiftAmt Offset amount for instructions to ignore alignment.
     */
    AheadBTB(unsigned numEntries, unsigned tagBits,
               unsigned instShiftAmt, unsigned numThreads);
#endif


    /** Updates the BTB with the branch info of a block and execution result.
     *  This function:
     *  1. Updates existing entries with new information
     *  2. Adds new entries if necessary
     *  3. Updates MRU information
     */
    void update(const PredictionUpdateContext &context,
                const PreparedUpdate &update) override;



    void printBTBEntry(const BranchInfo &e, uint64_t tick = 0) {
        DPRINTF(BTB, "Branch candidate: pc:%#lx, size:%d, target:%#lx, \
            cond:%d, indirect:%d, call:%d, return:%d, tick:%lu\n",
            e.pc, e.size, e.target, e.isCond, e.isIndirect,
            e.isCall, e.isReturn, tick);
    }

    std::vector<BTBEntry> collectEntriesToUpdateFromS3Pred(
        const std::vector<BTBEntry>& old_entries,
        FullBTBPrediction &s3Pred);

    void printTickedBTBEntry(const TickedBTBEntry &e) {
        printBTBEntry(e.branch, e.tick);
    }

    template<class Entry>
    void dumpBTBEntries(const std::vector<Entry> &es) {
        DPRINTF(BTB, "BTB entries:\n");
        for (const auto &entry : es) {
            printBTBEntry(entry.branch);
        }
    }

    void dumpTickedBTBEntries(const std::vector<TickedBTBEntry> &es) {
        DPRINTF(BTB, "BTB entries:\n");
        for (const auto &entry : es) {
            printTickedBTBEntry(entry);
        }
    }

    void dumpMruList(const BTBHeap &list) {
        DPRINTF(BTB, "MRU list:\n");
        for (const auto &it: list) {
            printTickedBTBEntry(*it);
        }
    }


    void invalidateEntryByPC(Addr branchPC, ThreadID tid = 0,
                             uint8_t asidHash = 0);
    void updateUsingS3Pred(FullBTBPrediction &s3Pred, const Addr previousPC);

  private:
    /** Returns the index into the BTB, based on the branch's PC.
     *  The index is calculated as: (pc >> idxShiftAmt) & idxMask
     *  where idxShiftAmt is:
     *  - log2(blockSize) if aligned to blockSize
     *  - 1 if not aligned to blockSize
     *  @param inst_PC The branch to look up.
     *  @return Returns the index into the BTB.
     */
    static constexpr unsigned AbtbHashHistoryLength = 5;
    static constexpr unsigned AbtbHashFoldedLength = 5;
    static constexpr unsigned AbtbHashBits = 4;

    inline Addr foldAbtbPhrHash(const boost::dynamic_bitset<> &history) const {
        Addr folded = 0;
        const unsigned hist_len =
            std::min<unsigned>(AbtbHashHistoryLength, history.size());
        for (unsigned bit = 0; bit < hist_len; ++bit) {
            if (history[bit]) {
                folded ^= (1ULL << (bit % AbtbHashFoldedLength));
            }
        }
        return folded & mask(AbtbHashBits);
    }

    inline Addr getIndex(Addr instPC, uint8_t asidHash, ThreadID tid,
                         Addr phrHash = 0) const {
        Addr baseIndex = (instPC >> idxShiftAmt) & idxMask;
        baseIndex ^= phrHash & idxMask;
        Addr index = xorAsidHashIntoIndex(
            baseIndex, floorLog2(numSets), asidHash);
        return partitionIndex(index, numSets, tid);
    }

    /** Returns the tag bits of a given address.
     *  The tag is calculated as: (pc >> tagShiftAmt) & tagMask
     *  where tagShiftAmt = idxShiftAmt + log2(numSets)
     *  @param inst_PC The branch's address.
     *  @return Returns the tag bits.
     */
    inline Addr getTag(Addr instPC, uint8_t asidHash) const {
        const unsigned shift = tagShiftAmt -
            (usesTidPartitionedStorage() ? 1 : 0);
        Addr baseTag = (instPC >> shift) & tagMask;
        return injectAsidHashIntoTag(baseTag, tagBits, asidHash);
    }

    /** Update the 2-bit saturating counter for conditional branches
     *  Counter range: [-2, 1]
     *  - Increment on taken (max 1)
     *  - Decrement on not taken (min -2)
     */
    void updateCtr(int &ctr, bool taken) {
        if (taken && ctr < 1) {ctr++;}
        if (!taken && ctr > -2) {ctr--;}
    }

    typedef struct BTBMeta
    {
        bool valid;
        Addr indexPhrHash;
        Addr lookupIndex;
        bool lookupIndexValid;
        std::vector<BTBEntry> hit_entries;
        BTBMeta()
            : valid(false), indexPhrHash(0), lookupIndex(0),
              lookupIndexValid(false)
        {}
    }BTBMeta;

    /**
    * Per-thread ABTB prediction-time state. The BTB storage itself remains
    * shared, but the ahead-read pipeline must not be shared across SMT
    * threads because index read and tag compare occur in different cycles.
    */
    struct ThreadState
    {
        // metadata for BTB, set in putPCHistory, used in update
        std::shared_ptr<BTBMeta> meta;

        /**
        * lastPredEntries is used in updateUsingS3Pred() to store hit entries
        * during prediction. It holds the hit entries for later S3 update.
        * Because gem5 generate pred and updateUsingS3Pred finish in the same
        * cycle, we can use this instead of BTBMeta.
        */
        std::vector<BTBEntry> lastPredEntries;
        Addr lastPredIndexPhrHash = 0;
        Addr lastPredLookupIndex = 0;
        bool lastPredLookupIndexValid = false;
        Addr currentLookupIndex = 0;
        bool currentLookupIndexValid = false;

        std::queue<std::tuple<Addr, Addr, BTBSet>> aheadReadBtbEntries;
    };

    ThreadID predictorTid(const std::vector<FullBTBPrediction> &stagePreds) const;
    ThreadState &threadState(ThreadID tid);
    const ThreadState &threadState(ThreadID tid) const;

    /** Process BTB entries for prediction
     *  @param entries Vector of BTB entries to process
     *  @param startAddr Start address of the fetch block
     *  @return Vector of processed entries in program order
     */
    std::vector<TickedBTBEntry> processEntries(const std::vector<TickedBTBEntry>& entries, 
                                              Addr startAddr);
    std::vector<TickedBTBEntry> processEntriesNoSideEffect(
        const std::vector<TickedBTBEntry>& entries, Addr startAddr) const;

    /** Fill predictions for pipeline stages
     *  @param entries Processed BTB entries
     *  @param stagePreds Vector of predictions for each stage
     */
    void fillStagePredictions(const std::vector<TickedBTBEntry>& entries,
                             std::vector<FullBTBPrediction>& stagePreds);

    /** Update prediction metadata
     *  @param entries Processed BTB entries
     */
    void updatePredictionMeta(const std::vector<TickedBTBEntry>& entries,
                               std::vector<FullBTBPrediction>& stagePreds,
                               ThreadID tid,
                               Addr indexPhrHash);

    /** Process prediction metadata and old entries
     *  @param meta BTB metadata from prediction
     *  @param end_inst_pc End PC of the executed instructions
     *  @return Processed old BTB entries
     */
    std::vector<BTBEntry> processOldEntries(const std::vector<BTBEntry>& hit_entries,
                                            Addr end_inst_pc);

    /** Get the previous PC from the fetch stream
     *  @param stream Fetch stream containing prediction info
     *  @return Previous PC
     */
    Addr getPreviousPC(const PredictionUpdateContext &context);

    /** Check branch prediction hit status
     *  @param stream Fetch stream containing execution results
     *  @param meta BTB metadata from prediction
     */
    void checkPredictionHit(const PredictionUpdateContext &context,
                            const BTBMeta* meta,
                            const PreparedUpdate &update);

    /** Update or replace BTB entry
     *  @param btb_idx Index of the BTB entry
     *  @param btb_tag Tag of the BTB entry
     *  @param entry Entry to update/replace
     *  @param actual_taken Whether this entry was actually taken
     *  @param actual_target Actual target when this entry was taken
     */
    void updateBTBEntry(
        Addr btb_idx, Addr btb_tag, const BTBEntry &entry,
        bool actual_taken, Addr actual_target, uint8_t asidHash = 0);

    /*
     * Comparator for MRU heap
     * Returns true if a's timestamp is larger than b's
     * This creates a min-heap where the oldest entry is at the top
     */
    struct older
    {
        bool operator()(const BTBSetIter &a, const BTBSetIter &b) const
        {
            return a->tick > b->tick;
        }
    };

    /**
     * @brief check if the entries in the vector are in ascending order, means the pc is in ascending order
     * 
     * @param es 
     */
    template<class Entry>
    void checkAscending(std::vector<Entry> &es) {
        Addr last = 0;
        bool first = true;
        bool misorder = false;
        for (auto &entry : es) {
            if (!first && entry.branch.pc <= last) {
                misorder = true;
                break;
            }
            last = entry.branch.pc;
            first = false;
        }
        if (misorder) {
            panic("BTB entries are not in ascending order");
        }
    }

    /** Looks up an address for all possible entries in the BTB. Address are aligned in this function
     *  @param inst_PC The address of the block to look up.
     *  @return Returns all hit BTB entries.
     */
    std::vector<TickedBTBEntry> lookup(Addr block_pc, ThreadID tid,
                                       uint8_t asidHash,
                                       Addr indexPhrHash);
    std::vector<TickedBTBEntry> lookupNoSideEffect(
        Addr block_pc, ThreadID tid, uint8_t asidHash,
        Addr indexPhrHash) const;

    /** Helper function to lookup entries in a single block
     * @param block_pc The aligned PC to lookup
     * @return Vector of matching BTB entries
     */
    std::vector<TickedBTBEntry> lookupSingleBlock(Addr block_pc, ThreadID tid,
                                                  uint8_t asidHash,
                                                  Addr indexPhrHash);
    std::vector<TickedBTBEntry> lookupSingleBlockNoSideEffect(
        Addr block_pc, ThreadID tid, uint8_t asidHash,
        Addr indexPhrHash) const;

    /** The BTB structure:
     *  - Organized as numSets sets
     *  - Each set has numWays ways
     *  - Total size = numSets * numWays = numEntries
     */
    std::vector<BTBSet> btb;

    /** MRU tracking:
     *  - One heap per set
     *  - Each heap tracks the MRU order of entries in that set
     *  - Oldest entry is at the top of heap
     */
    std::vector<BTBHeap> mruList;

    /** BTB configuration parameters */
    unsigned numEntries;    // Total number of entries
    unsigned numWays;       // Number of ways per set
    unsigned numSets;       // Number of sets (numEntries/numWays)
    unsigned numThreads;    // Number of SMT threads with isolated pipeline state
    std::vector<ThreadState> threadStates;

#ifdef UNIT_TEST
    uint64_t blockSize{32};  // max size in byte of a Fetch Block
#endif
    // AheadBTB is never half-aligned, always uses single block lookup



    /** Address calculation masks and shifts */
    Addr idxMask;          // Mask for extracting index bits
    unsigned tagBits;      // Number of tag bits
    bool usingS3Pred;   // Whether to use S3 prediction for update
    Addr tagMask;          // Mask for extracting tag bits
    unsigned idxShiftAmt;  // Amount to shift PC for index
    unsigned tagShiftAmt;  // Amount to shift PC for tag

    /** Branch counter */
    unsigned numBr;  // Number of branches seen

    enum Mode {
        READ, WRITE, EVICT
    };

#ifdef UNIT_TEST
    typedef uint64_t Scalar;
#else
    typedef statistics::Scalar Scalar;
#endif

#ifdef UNIT_TEST
    struct BTBStats {
#else
    struct BTBStats : public statistics::Group {
#endif

        Scalar predMiss;
        Scalar predHit;
        Scalar updateMiss;
        Scalar updateHit;
        Scalar updateExisting;
        Scalar updateReplace;
        Scalar updateReplaceValidOne;

        Scalar S0Predmiss;
        Scalar S0PredUseUBTB;
        Scalar S0PredUseABTB;

        // per branch statistics
        Scalar allBranchHits;
        Scalar allBranchHitTakens;
        Scalar allBranchHitNotTakens;
        Scalar allBranchMisses;
        Scalar allBranchMissTakens;
        Scalar allBranchMissNotTakens;

        Scalar condHits;
        Scalar condHitTakens;
        Scalar condHitNotTakens;
        Scalar condMisses;
        Scalar condMissTakens;
        Scalar condMissNotTakens;
        Scalar condPredCorrect;
        Scalar condPredWrong;

        Scalar uncondHits;
        Scalar uncondMisses;

        Scalar indirectHits;
        Scalar indirectMisses;
        Scalar indirectPredCorrect;
        Scalar indirectPredWrong;

        Scalar callHits;
        Scalar callMisses;

        Scalar returnHits;
        Scalar returnMisses;

#ifndef UNIT_TEST
        BTBStats(statistics::Group* parent);
#endif
    } btbStats;

};

// Close conditional namespace wrapper for testing
#ifdef UNIT_TEST
} // namespace test
#endif

} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5

#endif // __CPU_PRED_BTB_BTB_HH__
