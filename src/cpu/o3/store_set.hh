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

#ifndef __CPU_O3_STORE_SET_HH__
#define __CPU_O3_STORE_SET_HH__

#include <array>
#include <cmath>
#include <list>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "base/types.hh"
#include "cpu/inst_seq.hh"

namespace gem5
{

namespace o3
{

struct ltseqnum
{
    bool
    operator()(const InstSeqNum &lhs, const InstSeqNum &rhs) const
    {
        return lhs > rhs;
    }
};

/**
 * Implements a store set predictor for determining if memory
 * instructions are dependent upon each other.  See paper "Memory
 * Dependence Prediction using Store Sets" by Chrysos and Emer.  SSID
 * stands for Store Set ID, SSIT stands for Store Set ID Table, and
 * LFST is Last Fetched Store Table.
 */
class StoreSet
{
  public:
    typedef unsigned SSID;

  public:
    /** Default constructor.  init() must be called prior to use. */
    StoreSet() { };

    /** Creates store set predictor with given table sizes. */
    StoreSet(uint64_t clear_period, int SSIT_size, int LFST_size,int _store_set_clear_thres, int _LFSTEntrySize);

    /** Default destructor. */
    ~StoreSet();

    /** Initializes the store set predictor with the given table sizes. */
    void init(uint64_t clear_period, int clear_period_thres, int _SSIT_size, int _LFST_size, int _LFST_entry_size);

    /** Records a memory ordering violation between the younger load
     * and the older store. */
    void violation(Addr store_PC, Addr load_PC);

    /** Clears the store set predictor every so often so that all the
     * entries aren't used and stores are constantly predicted as
     * conflicting.
     */
    void checkClear(Cycles curCycle);

    /** Inserts a load into the store set predictor.  This does nothing but
     * is included in case other predictors require a similar function.
     */
    void insertLoad(Addr load_PC, InstSeqNum load_seq_num,Cycles curCycle);

    /** Inserts a store into the store set predictor.  Updates the
     * LFST if the store has a valid SSID. */
    void insertStore(Addr store_PC, InstSeqNum store_seq_num, ThreadID tid, Cycles curCycle);

    /** Checks if the instruction with the given PC is dependent upon
     * any store.  @return Returns the sequence number of the store
     * instruction this PC is dependent upon.  Returns 0 if none.
     */
    std::vector<InstSeqNum> checkInst(Addr PC);

    /** Records this PC/sequence number as issued. */
    void issued(Addr issued_PC, InstSeqNum issued_seq_num, bool is_store);

    /** Squashes for a specific thread until the given sequence number. */
    void squash(InstSeqNum squashed_num, ThreadID tid);

    /** Resets all tables. */
    void clear();

    /** Debug function to dump the contents of the store list. */
    void dump();
    bool checkInstStrict(Addr pc);

    // Host-only diagnostic state; never allocated in the native OFF path.
    struct Observation
    {
        uint64_t queries = 0, ssitHits = 0, queryAliases = 0;
        uint64_t trainingCalls = 0, trainingAliases = 0;
        uint64_t allocatedEntries = 0, validEntries = 0, peakValidEntries = 0;
        uint64_t lfstInsertions = 0, lfstOverwrites = 0, clears = 0;
        std::array<uint64_t, 5> occupancy{};
        std::vector<Addr> lastTrainingPC;

        void reset()
        {
            auto tags = std::move(lastTrainingPC);
            auto valid = validEntries;
            *this = Observation{};
            lastTrainingPC = std::move(tags);
            validEntries = peakValidEntries = valid;
        }
    };
    void configure(bool observe, bool two_chunk_hash);
    const Observation *observations() const { return observation.get(); }
    Observation *observations() { return observation.get(); }
  private:

    std::unique_ptr<Observation> observation;
    bool twoChunkHash = false;

    uint64_t lastClearPeriodCycle=0;
    Addr XORFold(Addr pc, uint64_t resetWidth);
    int findVictimInLFSTEntry(int store_SSID);

    /** Calculates the index into the SSIT based on the PC. */
    // inline int calcIndex(Addr PC)
    // { return (PC >> offsetBits) & indexMask; }
    inline int calcIndexSSIT(Addr pc)
    {
        if (twoChunkHash) {
            const Addr shifted = pc >> 1;
            return (shifted ^ (shifted >> (int)log2(SSITSize))) & indexMask;
        }
        return XORFold(pc,log2(SSITSize));
    }

    /** Calculates a Store Set ID based on the PC. */
    // inline SSID calcSSID(Addr PC)
    // { return ((PC ^ (PC >> 10)) % LFSTSize); }
    inline SSID calcSSID(Addr pc)
    { return XORFold(calcIndexSSIT(pc),log2(LFSTSize)); }

    /** The Store Set ID Table. */
    std::vector<SSID> SSIT;

    /** Bit vector to tell if the SSIT has a valid entry. */
    std::vector<bool> validSSIT,SSITStrict;

    /** Last Fetched Store Table. */
    std::vector<std::vector<InstSeqNum>> LFSTLarge,LFSTLargePC;
    std::vector<InstSeqNum> VictimEntryID;

    /** Bit vector to tell if the LFST has a valid entry. */
    std::vector<std::vector<bool>> validLFSTLarge;

    /** Map of stores that have been inserted into the store set, but
     * not yet issued or squashed.
     */
    // std::map<InstSeqNum, int, ltseqnum> storeList;

    typedef std::map<InstSeqNum, int, ltseqnum>::iterator SeqNumMapIt;

    /** Number of loads/stores to process before wiping predictor so all
     * entries don't get saturated
     */
    uint64_t clearPeriod;

    /** Store Set ID Table size, in entries. */
    int SSITSize;

    /** Last Fetched Store Table size, in entries. */
    int LFSTSize;

    int LFSTEntrySize;
    uint64_t clearPeriodThreshold;

    /** Mask to obtain the index. */
    int indexMask;

    // HACK: Hardcoded for now.
    int offsetBits;

    /** Number of memory operations predicted since last clear of predictor */
    int memOpsPred;
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_STORE_SET_HH__
