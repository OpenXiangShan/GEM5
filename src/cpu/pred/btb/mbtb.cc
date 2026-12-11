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


#include "cpu/pred/btb/mbtb.hh"

#include "base/intmath.hh"

// Additional conditional includes based on build mode
#ifdef UNIT_TEST
    #include "cpu/pred/btb/test/test_dprintf.hh"
#else
    #include "base/trace.hh"
    #include "debug/AheadPipeline.hh"
    #include "debug/Fetch.hh"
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

/*
 * MBTB Constructor
 * Initializes:
 * - MBTB structure (sets and ways)
 * - MRU tracking for each set
 * - Address calculation parameters (index/tag masks and shifts)
 * - Always uses half-aligned mode (64-byte block coverage)
 */
#ifdef UNIT_TEST
// Test constructor for unit testing mode
MBTB::MBTB(unsigned numEntries, unsigned tagBits, unsigned numWays,
           unsigned numDelay, unsigned victimCacheSize)
    : TimedBaseBTBPredictor(),
      victimCacheSize(victimCacheSize),
      numEntries(numEntries),
      numWays(numWays),
      tagBits(tagBits)
{
    setNumDelay(numDelay);
    btbStats.init(numWays);
#else
// Production constructor
MBTB::MBTB(const Params &p)
    : TimedBaseBTBPredictor(p),
    victimCacheSize(p.victimCacheSize),
    numEntries(p.numEntries),
    numWays(p.numWays),
    tagBits(p.tagBits),
    btbStats(this, p.numWays)
{
    // MBTB doesn't support ahead-pipelined stages
#endif
    // Calculate shift amounts for index calculation
    // MBTB is always half-aligned: | tag | idx | SRAM | block offset | instShiftAmt
    idxShiftAmt = floorLog2(blockSize) + floorLog2(numSRAM);

    // For dual SRAM: each SRAM has numWays ways, total still numWays*numSRAM
    assert(numEntries % (numWays * numSRAM) == 0);
    numSets = numEntries / (numWays * numSRAM); // Each SRAM has numSets sets

    if (!isPowerOf2(numEntries)) {
        fatal("BTB entries is not a power of 2!");
    }

    // Initialize dual SRAM BTB structure and MRU tracking
    sram0.resize(numSets);
    sram1.resize(numSets);
    mru0.resize(numSets);
    mru1.resize(numSets);
    
    // Initialize SRAM0
    for (unsigned i = 0; i < numSets; ++i) {
        auto &set = sram0[i];
        set.resize(numWays);
        auto it = set.begin();
        for (; it != set.end(); it++) {
            it->valid = false;
            mru0[i].push_back(it);
        }
        std::make_heap(mru0[i].begin(), mru0[i].end(), older());
    }
    
    // Initialize SRAM1
    for (unsigned i = 0; i < numSets; ++i) {
        auto &set = sram1[i];
        set.resize(numWays);
        auto it = set.begin();
        for (; it != set.end(); it++) {
            it->valid = false;
            mru1[i].push_back(it);
        }
        std::make_heap(mru1[i].begin(), mru1[i].end(), older());
    }

    // | tag | idx | SRAM | block offset | instShiftAmt
    idxMask = numSets - 1;

    tagMask = (1UL << tagBits) - 1;
    // MBTB uses standard tag shift calculation
    tagShiftAmt = idxShiftAmt + floorLog2(numSets);

    // Initialize victim cache
    victimCaches.resize(o3::MaxThreads);
    for (auto &cache : victimCaches) {
        cache.resize(victimCacheSize);
        for (auto &entry : cache) {
            entry.valid = false;
            entry.tick = 0;
        }
    }

    threadMeta.resize(o3::MaxThreads);

    DPRINTF(BTB, "numEntries %d, numSets %d, numWays %d, tagBits %d, tagShiftAmt %d, "
        "idxMask %#lx, tagMask %#lx, victimCacheSize %d\n",
        numEntries, numSets, numWays, tagBits, tagShiftAmt, idxMask, tagMask, victimCacheSize);

#ifndef UNIT_TEST
    hasDB = true;
    dbName = std::string("MainBTB");
#endif
}

#ifndef UNIT_TEST
void
MBTB::tickStart()
{
    // nothing to do
}

void
MBTB::tick() {}

void
MBTB::setTrace()
{
    if (enableDB) {
        std::vector<std::pair<std::string, DataType>> fields_vec = {
            std::make_pair("pc", UINT64),
            std::make_pair("brType", UINT64),
            std::make_pair("target", UINT64),
            std::make_pair("idx", UINT64),
            std::make_pair("mode", UINT64),
            std::make_pair("hit", UINT64)
        };
        btbTrace = _db->addAndGetTrace("MainBTBTrace", fields_vec);
        btbTrace->init_table();
    }
}
#endif

/**
 * Process BTB entries:
 * 1. Sort entries by PC order
 * 2. Remove entries before the start PC
 */
std::vector<MBTB::TickedBTBEntry>
MBTB::processEntries(const std::vector<TickedBTBEntry>& entries, Addr startAddr)
{
    auto processed_entries = entries;
    
    // Sort by instruction order
    std::sort(processed_entries.begin(), processed_entries.end(), 
             [](const BTBEntry &a, const BTBEntry &b) {
                 return a.branch.pc < b.branch.pc;
             });
    
    // Remove entries before the start PC
    auto it = std::remove_if(processed_entries.begin(), processed_entries.end(),
                           [startAddr](const BTBEntry &e) {
                               return e.branch.pc < startAddr;
                           });
    processed_entries.erase(it, processed_entries.end());

    // remove entries after the range of mBTB
    Addr mbtb_end = predictionBlockEnd(startAddr, predictWidth);
    it = std::remove_if(processed_entries.begin(), processed_entries.end(),
                        [mbtb_end](const BTBEntry &e) {
                            return e.branch.pc >= mbtb_end;
                        });
    processed_entries.erase(it, processed_entries.end());

    int hitNum = processed_entries.size();
    bool hit = hitNum > 0;
    // Update prediction statistics
    if (hit) {
        DPRINTF(BTB, "BTB: lookup hit, dumping hit entry\n");
        btbStats.predHit++;
        btbStats.predHitNum += hitNum;
        btbStats.predHitCount.sample(hitNum);
        for (auto &entry: processed_entries) {
            printTickedBTBEntry(entry);
        }
    } else {
        btbStats.predMiss++;
        DPRINTF(BTB, "BTB: lookup miss\n");
    }
    return processed_entries;
}

std::vector<MBTB::TickedBTBEntry>
MBTB::processEntriesNoSideEffect(const std::vector<TickedBTBEntry>& entries,
                                 Addr startAddr) const
{
    auto processed_entries = entries;

    std::sort(processed_entries.begin(), processed_entries.end(),
             [](const BTBEntry &a, const BTBEntry &b) {
                 return a.branch.pc < b.branch.pc;
             });

    auto it = std::remove_if(processed_entries.begin(), processed_entries.end(),
                           [startAddr](const BTBEntry &e) {
                               return e.branch.pc < startAddr;
                           });
    processed_entries.erase(it, processed_entries.end());

    Addr mbtb_end = predictionBlockEnd(startAddr, predictWidth);
    it = std::remove_if(processed_entries.begin(), processed_entries.end(),
                        [mbtb_end](const BTBEntry &e) {
                            return e.branch.pc >= mbtb_end;
                        });
    processed_entries.erase(it, processed_entries.end());

    return processed_entries;
}

/**
 * Fill predictions for each pipeline stage:
 * 1. Copy BTB entries
 * 2. Set conditional branch predictions
 * 3. Set indirect branch targets
 */
void
MBTB::fillStagePredictions(const std::vector<TickedBTBEntry>& entries,
                                    std::vector<FullBTBPrediction>& stagePreds)
{

    FillStageLoop(s) {
        DPRINTF(BTB, "BTB: assigning prediction for stage %d\n", s);
        // Copy BTB entries to stage prediction
        stagePreds[s].valid = true;
        stagePreds[s].btbEntries.clear();
        for (auto e : entries) {
            stagePreds[s].btbEntries.push_back(BTBEntry(e));
        }
        checkAscending(stagePreds[s].btbEntries);
        if (s == getDelay()) dumpBTBEntries(stagePreds[s].btbEntries);

        stagePreds[s].predTick = curTick();
    }


}

/**
 * Update metadata for later stages:
 * 1. Clear old metadata
 * 2. Save current BTB entries
 */
void
MBTB::updatePredictionMeta(const std::vector<TickedBTBEntry>& entries,
                                   std::vector<FullBTBPrediction>& stagePreds)
{
    const ThreadID tid = stagePreds.empty() ? 0 : stagePreds.front().tid;
    assert(tid < threadMeta.size());

    // Save current BTB entries
    for (auto e: entries) {
        threadMeta[tid]->hit_entries.push_back(BTBEntry(e));
    }
}

void
MBTB::putPCHistory(Addr startAddr,
                         const boost::dynamic_bitset<> &history,
                         std::vector<FullBTBPrediction> &stagePreds)
{
    const ThreadID tid = stagePreds.empty() ? 0 : stagePreds.front().tid;
    assert(tid < threadMeta.size());
    threadMeta[tid] = std::make_shared<BTBMeta>();
    const uint8_t asidHash = stagePreds.empty() ? 0 : stagePreds.front().asidHash;
    // Lookup all matching entries in BTB
    auto find_entries = lookup(startAddr, tid, asidHash, threadMeta[tid]);

    // Process BTB entries
    auto processed_entries = processEntries(find_entries, startAddr);
    
    // Fill predictions for each pipeline stage
    fillStagePredictions(processed_entries, stagePreds);
    
    // Update metadata for later stages
    updatePredictionMeta(processed_entries, stagePreds);

    if (sideS3LookupHook && !stagePreds.empty()) {
        const auto &native = nativeEntries(tid);
        auto augmented = native;
        sideS3LookupHook(tid, startAddr, asidHash, augmented);
        for (auto &entry : augmented) {
            const auto pc = entry.branch.pc;
            const bool nativeHit = std::any_of(
                native.begin(), native.end(),
                [pc](const auto &hit) { return hit.branch.pc == pc; });
            if (!nativeHit) {
                entry.fromPrefetchSideBuffer = true;
                entry.source = getComponentIdx();
                threadMeta[tid]->sideBufferPCs.push_back(pc);
            }
        }
        FillStageLoop(s) {
            auto &predictions = stagePreds[s].btbEntries;
            predictions.assign(augmented.begin(), augmented.end());
            checkAscending(predictions);
        }
    }
}

std::vector<BTBEntry>
MBTB::lookupEntriesNoSideEffect(Addr pc, ThreadID tid, uint8_t asidHash) const
{
    auto entries = processEntriesNoSideEffect(
        lookupNoSideEffect(pc, tid, asidHash), pc);
    return {entries.begin(), entries.end()};
}

void
MBTB::insertPrefetchEntry(const BTBEntry &entry, uint8_t asidHash,
                          bool lowPriorityTimestamp, ThreadID tid)
{
    if (!entry.valid || entry.branch.size == 0) {
        return;
    }

    Addr alignedPC = entry.branch.pc & ~(blockSize - 1);
    int sram_id = getSRAMId(alignedPC);
    auto &target_sram = (sram_id == 0) ? sram0 : sram1;
    auto &target_mru = (sram_id == 0) ? mru0 : mru1;
    Addr btb_idx = getIndex(entry.branch.pc, asidHash, tid);

    BTBEntry entry_to_write = entry;
    entry_to_write.valid = true;
    entry_to_write.fromPrefetchSideBuffer = false;
    entry_to_write.tag = getTag(entry.branch.pc, asidHash);
    entry_to_write.source = getComponentIdx();

    for (auto it = target_sram[btb_idx].begin();
         it != target_sram[btb_idx].end(); ++it) {
        if (it->valid && it->branch.pc == entry.branch.pc &&
            it->tag == entry_to_write.tag) {
            if (lowPriorityTimestamp) {
                return;
            }
            if (entry_to_write.branch.isCond) {
                entry_to_write.ctr = it->ctr;
            }
            TickedBTBEntry ticked(entry_to_write, curTick());
            updateExistingInSRAMSet(
                btb_idx, target_mru[btb_idx], it, ticked, tid);
            return;
        }
    }

    auto &victimCache = victimCaches[tid];
    for (int i = 0; i < static_cast<int>(victimCache.size()); ++i) {
        if (victimCache[i].valid &&
            victimCache[i].branch.pc == entry.branch.pc &&
            victimCache[i].tag == entry_to_write.tag) {
            if (lowPriorityTimestamp) {
                return;
            }
            if (entry_to_write.branch.isCond) {
                entry_to_write.ctr = victimCache[i].ctr;
            }
            TickedBTBEntry ticked(entry_to_write, curTick());
            commitToVictimCache(i, ticked, tid);
            return;
        }
    }

    TickedBTBEntry ticked(entry_to_write,
                          lowPriorityTimestamp ? 0 : curTick());
    replaceOldestInSRAMSet(sram_id, btb_idx, target_mru[btb_idx], ticked, tid);
}

bool
MBTB::hadNativeHit(const FetchTarget &target, Addr pc)
{
    const auto meta = std::static_pointer_cast<BTBMeta>(
        target.predMetas[getComponentIdx()]);
    return meta && std::any_of(
        meta->hit_entries.begin(), meta->hit_entries.end(),
        [pc](const BTBEntry &entry) {
            return entry.valid && entry.branch.pc == pc;
        });
}

bool
MBTB::invalidateEntryByPC(Addr branchPC, ThreadID tid, uint8_t asidHash)
{
    bool invalidated = false;
    const Addr alignedPC = branchPC & ~(blockSize - 1);
    const int sram_id = getSRAMId(alignedPC);
    auto &target_sram = (sram_id == 0) ? sram0 : sram1;
    auto &target_mru = (sram_id == 0) ? mru0 : mru1;
    const Addr btb_idx = getIndex(branchPC, asidHash, tid);
    const Addr expected_tag = getTag(branchPC, asidHash);

    for (auto it = target_sram[btb_idx].begin();
         it != target_sram[btb_idx].end(); ++it) {
        if (it->valid && it->branch.pc == branchPC &&
            it->tag == expected_tag) {
            *it = TickedBTBEntry();
            invalidated = true;
        }
    }
    if (invalidated) {
        std::make_heap(target_mru[btb_idx].begin(),
                       target_mru[btb_idx].end(), older());
    }
    if (eraseFromVictimCacheByPC(branchPC, expected_tag, tid)) {
        invalidated = true;
    }
    reuseInvalidatedSlots |= invalidated;
    return invalidated;
}

std::vector<BranchPrediction>
MBTB::getPredictedEntriesNoSideEffect(Addr startAddr, ThreadID tid,
                                      uint8_t asidHash) const
{
    auto found_entries = lookupNoSideEffect(startAddr, tid, asidHash);
    auto processed_entries = processEntriesNoSideEffect(found_entries, startAddr);

    std::vector<BranchPrediction> entries;
    entries.reserve(processed_entries.size());
    for (const auto &entry : processed_entries) {
        entries.emplace_back(entry);
    }
    return entries;
}

std::shared_ptr<void>
MBTB::getPredictionMeta(ThreadID tid)
{
    if (tid >= threadMeta.size()) {
        return nullptr;
    }
    return threadMeta[tid];
}

void
MBTB::refreshPredictionMeta(Addr startAddr,
                            const boost::dynamic_bitset<> &history,
                            FullBTBPrediction &pred)
{
    (void)history;
    assert(pred.tid < threadMeta.size());
    threadMeta[pred.tid] = std::make_shared<BTBMeta>();
    auto &meta = threadMeta[pred.tid];
    auto found_entries = lookupNoSideEffect(
        startAddr, pred.tid, pred.asidHash);
    auto processed_entries = processEntriesNoSideEffect(found_entries, startAddr);
    for (const auto &entry : processed_entries) {
        meta->hit_entries.push_back(BTBEntry(entry));
    }
}

/**
 * Helper function to lookup entries in a single block
 * @param block_pc The aligned PC to lookup
 * @return Vector of matching BTB entries
 */
std::vector<MBTB::TickedBTBEntry>
MBTB::lookupSingleBlock(Addr block_pc, ThreadID tid, uint8_t asidHash)
{
    std::vector<TickedBTBEntry> res;
    if (block_pc & 0x1) {
        return res; // ignore false hit when lowest bit is 1
    }
    // Select SRAM based on 32B-aligned address
    int sram_id = getSRAMId(block_pc);
    auto& target_sram = (sram_id == 0) ? sram0 : sram1;
    auto& target_mru = (sram_id == 0) ? mru0 : mru1;
    
    Addr btb_idx = getIndex(block_pc, asidHash, tid);
    auto& btb_set = target_sram[btb_idx];
    assert(btb_idx < numSets);

    Addr current_tag = getTag(block_pc, asidHash);
    DPRINTF(BTB, "BTB: Doing tag comparison for SRAM%d index 0x%lx tag %#lx\n",
        sram_id, btb_idx, current_tag);
        
    for (auto &way : btb_set) {
        if (way.valid && way.tag == current_tag) {
            res.push_back(way);
            way.tick = curTick(); // Update timestamp for MRU
            std::make_heap(target_mru[btb_idx].begin(), target_mru[btb_idx].end(), older());
        }
    }
    return res;
}

std::vector<MBTB::TickedBTBEntry>
MBTB::lookupSingleBlockNoSideEffect(Addr block_pc, ThreadID tid,
                                    uint8_t asidHash) const
{
    std::vector<TickedBTBEntry> res;
    if (block_pc & 0x1) {
        return res;
    }

    int sram_id = getSRAMId(block_pc);
    const auto& target_sram = (sram_id == 0) ? sram0 : sram1;

    Addr btb_idx = getIndex(block_pc, asidHash, tid);
    const auto& btb_set = target_sram[btb_idx];
    assert(btb_idx < numSets);

    Addr current_tag = getTag(block_pc, asidHash);
    DPRINTF(BTB, "BTB no-side-effect lookup for SRAM%d index 0x%lx tag %#lx\n",
        sram_id, btb_idx, current_tag);

    for (const auto &way : btb_set) {
        if (way.valid && way.tag == current_tag) {
            res.push_back(way);
        }
    }
    return res;
}

std::vector<MBTB::TickedBTBEntry>
MBTB::lookup(Addr block_pc, ThreadID tid, uint8_t asidHash,
             std::shared_ptr<BTBMeta> meta)
{
    std::vector<TickedBTBEntry> res;
    if (block_pc & 0x1) {
        return res; // ignore false hit when lowest bit is 1
    }

    // MBTB always uses half-aligned lookup
    // Calculate 32B aligned address
    Addr alignedPC = block_pc & ~(blockSize - 1);
    // Lookup first 32B block
    res = lookupSingleBlock(alignedPC, tid, asidHash);
    const Addr next = alignedPC + blockSize;
    if (next - block_pc < predictionBlockEnd(block_pc, predictWidth) -
                          block_pc) {
        auto next_entries = lookupSingleBlock(next, tid, asidHash);
        res.insert(res.end(), next_entries.begin(), next_entries.end());
    }

    // lookup victim cache if victim cache is enabled
    if (victimCacheSize > 0) {
        auto victimResults = lookupVictimCache(block_pc, tid, asidHash);
        if (!victimResults.empty()) {
            DPRINTF(BTB, "Victim cache hit for lookup at %#lx\n", block_pc);
            btbStats.victimCacheHit++;
            res.insert(res.end(), victimResults.begin(), victimResults.end()); // merge victim results
        }
    }

    // Sort entries by PC order
    std::sort(res.begin(), res.end(),
             [](const TickedBTBEntry &a, const TickedBTBEntry &b) {
                 return a.branch.pc < b.branch.pc;
             });

    DPRINTF(BTB, "MBTB: Half-aligned lookup results:\n");
    // dumpTickedBTBEntries(res);
    return res;
}

std::vector<MBTB::TickedBTBEntry>
MBTB::lookupNoSideEffect(Addr block_pc, ThreadID tid,
                         uint8_t asidHash) const
{
    std::vector<TickedBTBEntry> res;
    if (block_pc & 0x1) {
        return res;
    }

    Addr alignedPC = block_pc & ~(blockSize - 1);
    res = lookupSingleBlockNoSideEffect(alignedPC, tid, asidHash);
    const Addr next = alignedPC + blockSize;
    if (next - block_pc < predictionBlockEnd(block_pc, predictWidth) -
                          block_pc) {
        auto next_entries = lookupSingleBlockNoSideEffect(next, tid, asidHash);
        res.insert(res.end(), next_entries.begin(), next_entries.end());
    }

    if (victimCacheSize > 0) {
        auto victimResults =
            lookupVictimCacheNoSideEffect(block_pc, tid, asidHash);
        res.insert(res.end(), victimResults.begin(), victimResults.end());
    }

    std::sort(res.begin(), res.end(),
             [](const TickedBTBEntry &a, const TickedBTBEntry &b) {
                 return a.branch.pc < b.branch.pc;
             });

    return res;
}

/**
 * Check if the branch was predicted correctly
 * Also check BTB prediction status
 */
void
MBTB::checkPredictionHit(
    const PredictionUpdateContext &stream, const BTBMeta* meta,
    const PreparedUpdate &update)
{
    bool pred_branch_hit = false;
    for (auto &e : meta->hit_entries) {
        if (update.outcome.valid && update.outcome.branch.pc == e.branch.pc) {
            pred_branch_hit = true;
            break;
        }
    }
    if (!pred_branch_hit && update.outcome.taken) {
        DPRINTF(BTB, "update miss detected, pc %#lx, predTick %lu\n",
                update.outcome.branch.pc, stream.predTick);
        btbStats.updateMiss++;
    } else {
        btbStats.updateHit++;
    }

}


/**
 * Update or replace BTB entry
 * 1. Look for matching entry
 * 2. for cond entry, if found, use the one in btb, since we need the up-to-date counter
 * 3. for indirect entry, update target if necessary
 * 4. Update existing entry or replace oldest entry
 * 5. Update MRU information
 */
void
MBTB::updateBTBEntry(
    const BTBEntry &entry, bool actual_taken, Addr actual_target,
    const PredictionUpdateContext &stream)
{
    btbStats.updateTotal++;
    // Select SRAM based on entry PC's 32B-aligned address
    Addr alignedPC = entry.branch.pc & ~(blockSize - 1);
    int sram_id = getSRAMId(alignedPC);
    auto& target_sram = (sram_id == 0) ? sram0 : sram1;
    auto& target_mru = (sram_id == 0) ? mru0 : mru1;
    
    // Calculate index and tag for this entry
    Addr btb_idx = getIndex(entry.branch.pc, stream.asidHash, stream.tid);

    // Look for matching entry in the target SRAM
    bool found = false;
    auto it = target_sram[btb_idx].begin();
    for (; it != target_sram[btb_idx].end(); it++) {
        if (it->valid && it->branch.pc == entry.branch.pc) {
            found = true;
            break;
        }
    }
    // Look for matching entry in victim cache
    bool found_in_vc = false;
    int vc_idx = -1;
    auto &victimCache = victimCaches[stream.tid];
    for (unsigned i = 0; i < victimCache.size(); ++i) {
        auto &vc_entry = victimCache[i];
        if (vc_entry.valid && vc_entry.branch.pc == entry.branch.pc) {
            found_in_vc = true;
            vc_idx = i;
            break;
        }
    }
    // Build updated entry using existing state (MBTB hit or VC hit) when applicable
    const BTBEntry* existing_ptr = nullptr;
    if (found) {
        existing_ptr = static_cast<const BTBEntry*>(&(*it));
    } else if (found_in_vc) {
        existing_ptr = static_cast<const BTBEntry*>(&victimCache[vc_idx]);
    }

    auto entry_to_write = buildUpdatedEntry(
        entry, actual_taken, actual_target, existing_ptr, stream);
    auto ticked_entry = TickedBTBEntry(entry_to_write, curTick());

    if (found) {
        // Update in-place in SRAM set
        updateExistingInSRAMSet(
            btb_idx, target_mru[btb_idx], it, ticked_entry, stream.tid);
    } else if (found_in_vc) {
        // In-place update in victim cache to avoid ping-ponging between MBTB and VC
        commitToVictimCache(vc_idx, ticked_entry, stream.tid);
        return;
    } else if (!(suppressSideBufferAlloc && entry.fromPrefetchSideBuffer)) {
        // Not found anywhere, replace oldest in SRAM set
        replaceOldestInSRAMSet(
            sram_id, btb_idx, target_mru[btb_idx], ticked_entry, stream.tid);
    }
}

BTBEntry
MBTB::buildUpdatedEntry(const BTBEntry &entry,
                        bool actual_taken,
                        Addr actual_target,
                        const BTBEntry* existing_entry,
                        const PredictionUpdateContext &stream)
{
    // Execution facts replace old attributes; only the live counter survives.
    auto entry_to_write = entry;
    entry_to_write.fromPrefetchSideBuffer = false;
    // Always recalculate tag based on the actual PC being written
    entry_to_write.tag = getTag(entry_to_write.branch.pc, stream.asidHash);
    // Keep a newly allocated conditional weakly taken, matching RTL.
    if (entry_to_write.branch.isCond) {
        if (existing_entry) {
            entry_to_write.ctr = existing_entry->ctr;
            updateCtr(entry_to_write.ctr, actual_taken);
        } else {
            entry_to_write.ctr = 0;
        }
    }

    // Update indirect target if necessary
    if (entry_to_write.branch.isIndirect && actual_taken) {
        entry_to_write.branch.target = actual_target;
    }
    return entry_to_write;
}

void
MBTB::updateExistingInSRAMSet(Addr btb_idx,
                              BTBHeap &heap,
                              BTBSetIter it_found,
                              const TickedBTBEntry &ticked_entry,
                              ThreadID tid)
{
    if (it_found->branch.target != ticked_entry.branch.target) {
        btbStats.updateFixTarget++;
    }
    // Update existing entry
    *it_found = ticked_entry;
#ifndef UNIT_TEST
    if (enableDB) {
        BTBTrace rec;
        rec.set(ticked_entry.branch.pc, ticked_entry.branch.getType(),
                ticked_entry.branch.target, btb_idx, Mode::WRITE, 1);
        btbTrace->write_record(rec);
    }
#endif
    btbStats.updateExisting++;
    std::make_heap(heap.begin(), heap.end(), older());

    // Ensure single source of truth: remove duplicate from victim cache if any
    if (eraseFromVictimCacheByPC(ticked_entry.branch.pc, ticked_entry.tag, tid)) {
        DPRINTF(BTB, "BTB: removed duplicate from VC after SRAM update, pc %#lx\n", ticked_entry.branch.pc);
    }
}

void
MBTB::replaceOldestInSRAMSet(int sram_id,
                             Addr btb_idx,
                             BTBHeap &heap,
                             const TickedBTBEntry &ticked_entry,
                             ThreadID tid)
{
    // Replace oldest entry in the set
    DPRINTF(BTB, "trying to replace entry in SRAM%d set %#lx\n", sram_id, btb_idx);
    // put the oldest entry in this set to the back of heap
    std::pop_heap(heap.begin(), heap.end(), older());
    auto entry_in_btb_now = heap.back();
    if (reuseInvalidatedSlots && entry_in_btb_now->valid) {
        auto it = std::find_if(heap.begin(), heap.end(),
            [](const auto &way) { return !way->valid; });
        if (it != heap.end()) {
            entry_in_btb_now = *it;
        }
    }
#ifndef UNIT_TEST
    if (enableDB) {
        BTBTrace rec;
        rec.set(entry_in_btb_now->branch.pc, entry_in_btb_now->branch.getType(),
                entry_in_btb_now->branch.target, btb_idx, Mode::EVICT, 0);
        btbTrace->write_record(rec);
    }
#endif
    if (entry_in_btb_now->valid) {
        // if all ways are really occupied, we need to replace valid entry
        // means 32B block is more than 4ways/ 4 branches
        btbStats.updateReplaceValidOne++;

        // Insert evicted entry into victim cache
        insertVictimCache(*entry_in_btb_now, tid);
    }
    btbStats.updateReplace++;
    DPRINTF(BTB, "BTB: Replacing entry with tag %#lx, pc %#lx in set %#lx\n",
            entry_in_btb_now->tag, entry_in_btb_now->branch.pc, btb_idx);
    *entry_in_btb_now = ticked_entry;
#ifndef UNIT_TEST
    if (enableDB) {
        BTBTrace rec;
        rec.set(entry_in_btb_now->branch.pc, entry_in_btb_now->branch.getType(),
                entry_in_btb_now->branch.target, btb_idx, Mode::WRITE, 0);
        btbTrace->write_record(rec);
    }
#endif
    std::make_heap(heap.begin(), heap.end(), older());

    // Ensure single source of truth: remove duplicate from victim cache if any
    if (eraseFromVictimCacheByPC(ticked_entry.branch.pc, ticked_entry.tag, tid)) {
        DPRINTF(BTB, "BTB: removed duplicate from VC after SRAM replace, pc %#lx\n", ticked_entry.branch.pc);
    }
}

void
MBTB::commitToVictimCache(int vc_idx, const TickedBTBEntry &ticked_entry,
                         ThreadID tid)
{
    auto &victimCache = victimCaches[tid];
    if (vc_idx >= 0 && (size_t)vc_idx < victimCache.size()) {
        victimCache[vc_idx] = ticked_entry;
        victimCache[vc_idx].valid = true;
    }
    btbStats.updateInVC++;
}

/*
 * Update BTB with execution results
 * Steps:
 * 1. Get old entries that were hit during prediction
 * 2. Remove entries that were not actually executed
 * 3. Update statistics
 * 4. Update existing entries or create new ones
 * 5. Update MRU information
 */
void
MBTB::update(
    const PredictionUpdateContext &stream, const PreparedUpdate &update)
{
    DPRINTF(BTB, "BTB: update called for pc %#lx\n", stream.startPC);
    auto meta = std::static_pointer_cast<BTBMeta>(
        stream.predMetas[getComponentIdx()]);
    // 1. Check prediction hit status, for stats recording
    checkPredictionHit(stream, meta.get(), update);

    for (const auto &branch : update.branches) {
        auto hit = std::find_if(
            meta->hit_entries.begin(), meta->hit_entries.end(),
            [&branch](const BTBEntry &entry) {
                return entry.branch.pc == branch.branch.pc;
            });
        if (hit == meta->hit_entries.end() && !branch.taken) {
            continue;
        }

        BTBEntry entry(branch.branch);
        entry.source = getComponentIdx();
        if (suppressSideBufferAlloc) {
            const auto &pcs = meta->sideBufferPCs;
            const auto pos = std::find(
                pcs.begin(), pcs.end(), branch.branch.pc);
            entry.fromPrefetchSideBuffer = pos != pcs.end();
        }
        if (hit == meta->hit_entries.end()) {
            btbStats.newEntry++;
            if (branch.branch.isCond) {
                btbStats.newEntryWithCond++;
            } else {
                btbStats.newEntryWithUncond++;
            }
        }
        updateBTBEntry(entry, branch.taken, branch.branch.target, stream);
    }
}

/**
 * Victim cache operations implementation
 */
std::vector<MBTB::TickedBTBEntry>
MBTB::lookupVictimCache(Addr block_pc, ThreadID tid, uint8_t asidHash)
{
    std::vector<TickedBTBEntry> results;
    const Addr end = predictionBlockEnd(block_pc, predictWidth);

    // Check both 32B blocks for half-aligned lookup
    for (auto &entry : victimCaches[tid]) {
        if (!entry.valid) continue;

        if (entry.branch.pc >= block_pc && entry.branch.pc < end) {
            Addr current_tag = getTag(entry.branch.pc, asidHash);
            if (entry.tag == current_tag) {
                results.push_back(entry);
                DPRINTF(BTB, "Victim cache hit for pc %#lx\n", entry.branch.pc);
                // refresh LRU timestamp on hit
                entry.tick = curTick();
            }
        }
    }

    return results;
}

std::vector<MBTB::TickedBTBEntry>
MBTB::lookupVictimCacheNoSideEffect(Addr block_pc, ThreadID tid,
                                   uint8_t asidHash) const
{
    std::vector<TickedBTBEntry> results;
    const Addr end = predictionBlockEnd(block_pc, predictWidth);

    for (const auto &entry : victimCaches[tid]) {
        if (!entry.valid) {
            continue;
        }

        if (entry.branch.pc >= block_pc && entry.branch.pc < end) {
            Addr current_tag = getTag(entry.branch.pc, asidHash);
            if (entry.tag == current_tag) {
                results.push_back(entry);
            }
        }
    }

    return results;
}


bool
MBTB::eraseFromVictimCacheByPC(Addr pc, Addr tag, ThreadID tid)
{
    // Shared SRAM writes are visible to every thread, so invalidate matching
    // entries in all private VCs. Partitioned SRAM writes affect only this tid.
    // Match the ASID-derived tag too, preserving other address spaces' entries.
    const unsigned firstTid = usesTidPartitionedStorage() ? tid : 0;
    const unsigned endTid = usesTidPartitionedStorage() ?
        tid + 1 : victimCaches.size();
    bool erased = false;
    for (unsigned cacheTid = firstTid; cacheTid < endTid; ++cacheTid) {
        for (auto &entry : victimCaches[cacheTid]) {
            if (entry.valid && entry.branch.pc == pc && entry.tag == tag) {
                entry.valid = false;
                erased = true;
                break;
            }
        }
    }
    return erased;
}

void
MBTB::insertVictimCache(const TickedBTBEntry& evicted_entry, ThreadID tid)
{
    if (victimCacheSize == 0) return;

    auto &victimCache = victimCaches[tid];

    // 1) If same PC exists, update and refresh tick
    for (auto &entry : victimCache) {
        if (entry.valid && entry.branch.pc == evicted_entry.branch.pc) {
            entry = evicted_entry;
            entry.tick = curTick();
            return;
        }
    }

    // 2) Try to find an invalid slot first
    for (auto &entry : victimCache) {
        if (!entry.valid) {
            entry = evicted_entry;
            entry.tick = curTick();
            entry.valid = true;
            return;
        }
    }

    // 3) No invalid slot: find LRU (smallest tick)
    auto lru_it = victimCache.begin();
    for (auto it = victimCache.begin(); it != victimCache.end(); ++it) {
        if (it->tick < lru_it->tick) {
            lru_it = it;
        }
    }
    DPRINTF(BTB, "LRU replace in victim cache, evict pc %#lx with pc %#lx\n",
            lru_it->branch.pc, evicted_entry.branch.pc);
    *lru_it = evicted_entry;
    lru_it->tick = curTick();
}

#ifndef UNIT_TEST

void
MBTB::commitBranch(const PredictionUpdateContext &context,
                   const BranchOutcome &outcome)
{
    auto meta = std::static_pointer_cast<BTBMeta>(
        context.predMetas[getComponentIdx()]);
    auto &hit_entries = meta->hit_entries;
    auto pc = outcome.branch.pc;
    auto npc = outcome.branch.target;
    bool this_branch_hit = false;
    auto entry = BTBEntry();
    for (auto e : hit_entries) {
        if (e.branch.pc == pc) {
            this_branch_hit = true;
            entry = e;
            break;
        }
    }
    bool this_branch_taken = outcome.taken || !outcome.branch.isCond;
    Addr this_branch_target = npc;
    if (this_branch_hit) {
        btbStats.allBranchHits++;
        if (this_branch_taken) {
            btbStats.allBranchHitTakens++;
        } else {
            btbStats.allBranchHitNotTakens++;
        }
        if (outcome.branch.isCond) {
            btbStats.condHits++;
            if (this_branch_taken) {
                btbStats.condHitTakens++;
            } else {
                btbStats.condHitNotTakens++;
            }

            bool pred_taken = entry.ctr >= 0;
            if (pred_taken == this_branch_taken) {
                btbStats.condPredCorrect++;
            } else {
                btbStats.condPredWrong++;
            }

        }
        if (!outcome.branch.isCond) {
            btbStats.uncondHits++;
        }
        if (outcome.branch.isIndirect) {
            btbStats.indirectHits++;
            Addr pred_target = entry.branch.target;
            if (pred_target == this_branch_target) {
                btbStats.indirectPredCorrect++;
            } else {
                btbStats.indirectPredWrong++;
            }
        }
        if (outcome.branch.isCall) {
            btbStats.callHits++;
        }
        if (outcome.branch.isReturn) {
            btbStats.returnHits++;
        }
    } else {
        btbStats.allBranchMisses++;
        if (this_branch_taken) {
            btbStats.allBranchMissTakens++;
        } else {
            btbStats.allBranchMissNotTakens++;
        }
        if (outcome.branch.isCond) {
            btbStats.condMisses++;
            if (this_branch_taken) {
                btbStats.condMissTakens++;
                btbStats.condPredWrong++;

            } else {
                btbStats.condMissNotTakens++;
                btbStats.condPredCorrect++;
            }
        }
        if (!outcome.branch.isCond) {
            btbStats.uncondMisses++;
        }
        if (outcome.branch.isIndirect) {
            btbStats.indirectMisses++;
            btbStats.indirectPredWrong++;
        }
        if (outcome.branch.isCall) {
            btbStats.callMisses++;
        }
        if (outcome.branch.isReturn) {
            btbStats.returnMisses++;
        }
    }
}
#endif

#ifndef UNIT_TEST
MBTB::BTBStats::BTBStats(statistics::Group* parent, int numWays) :
    statistics::Group(parent),
    ADD_STAT(newEntry, statistics::units::Count::get(), "number of new btb entries generated"),
    ADD_STAT(newEntryWithCond, statistics::units::Count::get(), "number of new btb entries generated with conditional branch"),
    ADD_STAT(newEntryWithUncond, statistics::units::Count::get(), "number of new btb entries generated with unconditional branch"),
    ADD_STAT(predMiss, statistics::units::Count::get(), "misses encountered on prediction"),
    ADD_STAT(predHit, statistics::units::Count::get(), "hits encountered on prediction"),
    ADD_STAT(predHitNum, statistics::units::Count::get(), "number of hits encountered on prediction"),
    ADD_STAT(updateMiss, statistics::units::Count::get(), "misses encountered on update"),
    ADD_STAT(updateHit, statistics::units::Count::get(), "hits encountered on update"),
    ADD_STAT(updateExisting, statistics::units::Count::get(), "existing entries updated"),
    ADD_STAT(updateReplace, statistics::units::Count::get(), "entries replaced"),
    ADD_STAT(updateReplaceValidOne, statistics::units::Count::get(), "entries replaced with valid entry"),
    ADD_STAT(updateInVC, statistics::units::Count::get(), "entries updated in victim cache"),
    ADD_STAT(updateTotal, statistics::units::Count::get(), "total number of entries updated"),
    ADD_STAT(updateFixTarget, statistics::units::Count::get(), "the number of fix entries target when update"),

    ADD_STAT(allBranchHits, statistics::units::Count::get(), "all types of branches committed that was predicted hit"),
    ADD_STAT(allBranchHitTakens, statistics::units::Count::get(), "all types of taken branches committed was that predicted hit"),
    ADD_STAT(allBranchHitNotTakens, statistics::units::Count::get(), "all types of not taken branches committed was that predicted hit"),
    ADD_STAT(allBranchMisses, statistics::units::Count::get(), "all types of branches committed that was predicted miss"),
    ADD_STAT(allBranchMissTakens, statistics::units::Count::get(), "all types of taken branches committed was that predicted miss"),
    ADD_STAT(allBranchMissNotTakens, statistics::units::Count::get(), "all types of not taken branches committed was that predicted miss"),
    ADD_STAT(condHits, statistics::units::Count::get(), "conditional branches committed that was predicted hit"),
    ADD_STAT(condHitTakens, statistics::units::Count::get(), "taken conditional branches committed was that predicted hit"),
    ADD_STAT(condHitNotTakens, statistics::units::Count::get(), "not taken conditional branches committed was that predicted hit"),
    ADD_STAT(condMisses, statistics::units::Count::get(), "conditional branches committed that was predicted miss"),
    ADD_STAT(condMissTakens, statistics::units::Count::get(), "taken conditional branches committed was that predicted miss"),
    ADD_STAT(condMissNotTakens, statistics::units::Count::get(), "not taken conditional branches committed was that predicted miss"),
    ADD_STAT(condPredCorrect, statistics::units::Count::get(), "conditional branches committed was that correctly predicted by btb"),
    ADD_STAT(condPredWrong, statistics::units::Count::get(), "conditional branches committed was that mispredicted by btb"),
    ADD_STAT(uncondHits, statistics::units::Count::get(), "unconditional branches committed that was predicted hit"),
    ADD_STAT(uncondMisses, statistics::units::Count::get(), "unconditional branches committed that was predicted miss"),
    ADD_STAT(indirectHits, statistics::units::Count::get(), "indirect branches committed that was predicted hit"),
    ADD_STAT(indirectMisses, statistics::units::Count::get(), "indirect branches committed that was predicted miss"),
    ADD_STAT(indirectPredCorrect, statistics::units::Count::get(), "indirect branches committed whose target was correctly predicted by btb"),
    ADD_STAT(indirectPredWrong, statistics::units::Count::get(), "indirect branches committed whose target was mispredicted by btb"),
    ADD_STAT(callHits, statistics::units::Count::get(), "calls committed that was predicted hit"),
    ADD_STAT(callMisses, statistics::units::Count::get(), "calls committed that was predicted miss"),
    ADD_STAT(returnHits, statistics::units::Count::get(), "returns committed that was predicted hit"),
    ADD_STAT(returnMisses, statistics::units::Count::get(), "returns committed that was predicted miss"),

    ADD_STAT(victimCacheHit, statistics::units::Count::get(), "victim cache hits")

{
    init(numWays);
}
#endif

void
MBTB::BTBStats::init(int numWays)
{
    predHitCount.init(0, numWays * numSRAM, 1);
}

// Close conditional namespace wrapper for testing
#ifdef UNIT_TEST
} // namespace test
#endif

} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5
