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


#include "cpu/pred/btb/btb_ubtb.hh"

#include "base/intmath.hh"
#include "base/trace.hh"
#include "common.hh"
#include "debug/Fetch.hh"

namespace gem5
{

namespace branch_prediction
{

namespace btb_pred
{

namespace
{

constexpr int NumOverrideReasonBuckets = 3;
constexpr int NumBoolBuckets = 2;

constexpr const char *OverrideReasonLabels[NumOverrideReasonBuckets] = {
    "fall_thru",
    "control_addr",
    "target"
};

constexpr const char *AbtbHitLabels[NumBoolBuckets] = {
    "abtb_miss",
    "abtb_hit"
};

constexpr const char *AfterSquashLabels[NumBoolBuckets] = {
    "normal",
    "after_squash"
};

int
overrideReasonBucket(OverrideReason reason)
{
    switch (reason) {
      case OverrideReason::FALL_THRU:
        return 0;
      case OverrideReason::CONTROL_ADDR:
        return 1;
      case OverrideReason::TARGET:
        return 2;
      case OverrideReason::NO_OVERRIDE:
        break;
    }

    return -1;
}

int
boolBucket(bool value)
{
    return value ? 1 : 0;
}

} // namespace

UBTB::UBTB(const Params &p)
    : TimedBaseBTBPredictor(p),
      lastPred(o3::MaxThreads),
      threadMeta(),
      ubtb(),
      mruList(),
      numEntries(p.numEntries),
      tagBits(p.tagBits),
      tagMask((1UL << p.tagBits) - 1),
      usingS3Pred(p.usingS3Pred),
      ubtbStats(this)
{
    fatal_if(!usingS3Pred && trainsAtResolve(),
             "uBTB outcome training requires trainingStage=Commit: "
             "resolve packets do not describe a complete fetch block");
    if (!isPowerOf2(numEntries)) {
        fatal("uBTB entries is not a power of 2!");
    }

    // Initialize uBTB structure and MRU tracking
    ubtb.resize(numEntries);
    mruList.clear();  // Start with empty list
    for (auto it = ubtb.begin(); it != ubtb.end(); it++) {
        it->valid = false;
        mruList.push_back(it);
    }
    std::make_heap(mruList.begin(), mruList.end(), older());

    hasDB = true;
    dbName = "ubtb";

    threadMeta.resize(o3::MaxThreads);
}


void
UBTB::setTrace()
{
    if (enableDB) {
        std::vector<std::pair<std::string, DataType>> fields_vec = {
            std::make_pair("pc", UINT64),  std::make_pair("brType", UINT64), std::make_pair("target", UINT64),
            std::make_pair("idx", UINT64), std::make_pair("mode", UINT64),   std::make_pair("hit", UINT64)};
        ubtbTrace = _db->addAndGetTrace("uBTBTrace", fields_vec);
        ubtbTrace->init_table();
    }
}

void
UBTB::PredStatistics(const TickedUBTBEntry entry, Addr startAddr)
{
    if (entry.valid) {
        Addr mbtb_end = predictionBlockEnd(startAddr, predictWidth);
        assert(entry.branch.pc >= startAddr && entry.branch.pc < mbtb_end);
        DPRINTF(UBTB, "UBTB: lookup hit: \n");
        ubtbStats.predHit += 1;
        printTickedUBTBEntry(entry);
    } else {
        ubtbStats.predMiss++;
        DPRINTF(UBTB, "uBTB: lookup miss\n");
    }
    return;
}

void
UBTB::fillStagePredictions(const TickedUBTBEntry &entry, std::vector<FullBTBPrediction> &stagePreds)
{
    FillStageLoop(s) {
        DPRINTF(UBTB, "UBTB: assigning prediction for stage %d\n", s);

        // Copy uBTB entries to stage prediction
        stagePreds[s].valid = true;
        stagePreds[s].btbEntries.clear();
        // Set predictions for each branch
        stagePreds[s].predTick = curTick();
    }

    if (entry.valid) {
        FillStageLoop(s) stagePreds[s].btbEntries.push_back(BTBEntry(entry));
        FillStageLoop(s) stagePreds[s].btbEntries.back().taken = true;
    }
}

void
UBTB::putPCHistory(Addr startAddr, const boost::dynamic_bitset<> &history, std::vector<FullBTBPrediction> &stagePreds)
{
    const ThreadID tid = stagePreds.empty() ? 0 : stagePreds.front().tid;
    assert(tid < threadMeta.size());
    threadMeta[tid] = std::make_shared<UBTBMeta>();
    const uint8_t asidHash = stagePreds.empty() ? 0 : stagePreds.front().asidHash;
    auto it = lookup(startAddr, tid, asidHash);
    auto& entry = threadMeta[tid]->hit_entry;
    entry = (it != ubtb.end()) ? *it : TickedUBTBEntry();

    PredStatistics(entry, startAddr);

    // Fill predictions for each pipeline stage
    if (sideS1LookupHook) {
        threadMeta[tid]->native_hit_entry = entry;
        std::vector<BTBEntry> entries;
        if (entry.valid) {
            entries.push_back(entry);
        }
        bool supplied = false;
        sideS1LookupHook(tid, startAddr, asidHash, entry.valid, entries,
                         supplied);
        if (!entry.valid && supplied && !entries.empty()) {
            entry = TickedUBTBEntry(entries.front(), curTick());
            entry.source = getComponentIdx();
        }
    }
    fillStagePredictions(entry, stagePreds);

    // Update metadata for later stages
    lastPred[tid].hit_entry = it;
}

void
UBTB::refreshPredictionMeta(Addr startAddr,
                            const boost::dynamic_bitset<> &history,
                            FullBTBPrediction &pred)
{
    (void)history;
    assert(pred.tid < threadMeta.size());
    threadMeta[pred.tid] = std::make_shared<UBTBMeta>();
    auto &meta = threadMeta[pred.tid];
    meta->hit_entry = lookupNoSideEffect(
        startAddr, pred.tid, pred.asidHash);
    if (sideS1LookupHook) {
        meta->native_hit_entry = meta->hit_entry;
    }
}

UBTB::UBTBIter
UBTB::lookup(Addr startAddr, ThreadID tid, uint8_t asidHash)
{
    if (startAddr & 0x1) {
        return ubtb.end();  // ignore false hit when lowest bit is 1
    }

    Addr current_tag = getTag(startAddr, asidHash);
    Addr block_end = predictionBlockEnd(startAddr, predictWidth);

    DPRINTF(UBTB, "UBTB: Doing tag comparison for tag %#lx\n", current_tag);

    auto [rangeBegin, rangeEnd] = threadRange(tid);
    auto it = std::find_if(rangeBegin, rangeEnd,
                           [current_tag, startAddr, block_end](const TickedUBTBEntry &way) {
                               return way.valid && way.tag == current_tag &&
                                      way.branch.pc >= startAddr && way.branch.pc < block_end;
                           });

    if (it != rangeEnd) {
        // Found a hit - verify no duplicates
        auto duplicate = std::find_if(std::next(it), rangeEnd,
                                      [current_tag, startAddr, block_end](const TickedUBTBEntry &way) {
            return way.valid && way.tag == current_tag &&
                   way.branch.pc >= startAddr && way.branch.pc < block_end;
        });
        if (duplicate != rangeEnd) {
            DPRINTF(UBTB, "UBTB: Multiple hits found in uBTB for the same tag %#lx\n", current_tag);
            duplicate->valid = false;  // invalidate the duplicate entry
        }
        // go on to update the mruList
        it->tick = curTick();  // Update timestamp for MRU
        // might be unnecessary, considering the heap is updated on every reaplacement
        std::make_heap(mruList.begin(), mruList.end(), older());
    }

    return it == rangeEnd ? ubtb.end() : it;
}

UBTB::TickedUBTBEntry
UBTB::lookupNoSideEffect(Addr startAddr, ThreadID tid,
                         uint8_t asidHash) const
{
    if (startAddr & 0x1) {
        return TickedUBTBEntry();
    }

    Addr current_tag = getTag(startAddr, asidHash);
    Addr block_end = predictionBlockEnd(startAddr, predictWidth);
    auto range_begin = ubtb.begin() + partitionBegin(numEntries, tid);
    auto range_end = ubtb.begin() + partitionEnd(numEntries, tid);
    auto it = std::find_if(range_begin, range_end,
                           [current_tag, startAddr, block_end]
                           (const TickedUBTBEntry &way) {
                               return way.valid && way.tag == current_tag &&
                                      way.branch.pc >= startAddr &&
                                      way.branch.pc < block_end;
                           });

    return it != range_end ? *it : TickedUBTBEntry();
}


void
UBTB::replaceOldEntry(UBTBIter oldEntryIter, const BTBEntry &newTakenEntry,
                      Addr startAddr, uint8_t asidHash)
{
    assert(newTakenEntry.valid);
    TickedUBTBEntry newEntry = TickedUBTBEntry(newTakenEntry, curTick());
    // important! this is so that target set by RAS or ITTAGE is used
    newEntry.branch.target = newTakenEntry.branch.target;
    newEntry.ctr = 0; // have a bug here:ubtb will accept ctr from mbtb, reset it to 0 at here
    // important: update tag (mbtb and ubtb have different tags, even diffferent tag length)
    newEntry.tag = getTag(startAddr, asidHash);
    newEntry.asidTag = asidHash;
    newEntry.fromPrefetchSideBuffer = false;
    *oldEntryIter = newEntry;
}


UBTB::UBTBIter
UBTB::promotePrefetchedEntry(const BTBEntry &entry, Addr startAddr,
                             ThreadID tid, uint8_t asidHash)
{
    if (!entry.valid || (startAddr & 0x1)) {
        return ubtb.end();
    }
    const Addr block_end = predictionBlockEnd(startAddr, predictWidth);
    if (entry.branch.pc < startAddr || entry.branch.pc >= block_end) {
        return ubtb.end();
    }

    auto existing = lookup(startAddr, tid, asidHash);
    if (existing != ubtb.end()) {
        BTBEntry tagged = entry;
        tagged.source = getComponentIdx();
        replaceOldEntry(existing, tagged, startAddr, asidHash);
        existing->uctr = 1;
        std::make_heap(mruList.begin(), mruList.end(), older());
        return existing;
    }

    auto [rangeBegin, rangeEnd] = threadRange(tid);
    UBTBIter target = rangeEnd;
    for (auto it = rangeBegin; it != rangeEnd; ++it) {
        if (!it->valid) {
            target = it;
            break;
        }
    }
    if (target == rangeEnd) {
        target = std::min_element(
            rangeBegin, rangeEnd,
            [](const TickedUBTBEntry &a, const TickedUBTBEntry &b) {
                return a.tick < b.tick;
            });
    }
    if (target == rangeEnd) {
        return ubtb.end();
    }
    BTBEntry tagged = entry;
    tagged.source = getComponentIdx();
    replaceOldEntry(target, tagged, startAddr, asidHash);
    target->uctr = 1;
    std::make_heap(mruList.begin(), mruList.end(), older());
    return target;
}

bool
UBTB::hadNativeHit(const FetchTarget &target, Addr pc)
{
    const auto meta = std::static_pointer_cast<UBTBMeta>(
        target.predMetas[getComponentIdx()]);
    return meta && meta->native_hit_entry.valid &&
           meta->native_hit_entry.branch.pc == pc;
}

bool
UBTB::invalidateEntryByPC(Addr branchPC, ThreadID tid, uint8_t asidHash)
{
    bool invalidated = false;
    auto [rangeBegin, rangeEnd] = threadRange(tid);
    for (auto it = rangeBegin; it != rangeEnd; ++it) {
        if (it->valid && it->branch.pc == branchPC &&
            it->asidTag == asidHash) {
            *it = TickedUBTBEntry();
            invalidated = true;
        }
    }
    if (invalidated) {
        std::make_heap(mruList.begin(), mruList.end(), older());
    }
    return invalidated;
}


void
UBTB::updateUsingS3Pred(FullBTBPrediction &s3Pred)
{
    if (!usingS3Pred) {
        return;
    }

    auto prediction = s3Pred.getTakenEntry();
    BTBEntry takenEntry(prediction.branch);
    takenEntry.valid = prediction.valid;
    if (takenEntry.valid) {
        ubtbStats.s3UpdateHits++;
    }else {
        ubtbStats.s3UpdateMisses++;
    }
    auto startAddr = s3Pred.bbStart;
    const ThreadID tid = s3Pred.tid;
    UBTBIter oldEntryIter = lastPred[tid].hit_entry;
    takenEntry.source = getComponentIdx();
    updateNewEntry(oldEntryIter, takenEntry, startAddr, tid,
                   s3Pred.asidHash);

}



void UBTB::updateNewEntry(UBTBIter oldEntryIter, const BTBEntry &takenEntry,
                          const Addr startAddr, ThreadID tid,
                          uint8_t asidHash)
{
    auto [rangeBegin, rangeEnd] = threadRange(tid);
    //using the FB final taken branch to update uBTB
    if (oldEntryIter != ubtb.end()) {
        assert(oldEntryIter->valid); //lookup() should only return valid entry
    }
    if (oldEntryIter != ubtb.end() && !takenEntry.valid) {
            // S0 has a hit entry, but S3 predicts fall through
            ubtbStats.s1Hits3FallThrough++;
            updateUCtr(oldEntryIter->uctr, false);
            if (oldEntryIter->uctr == 0) {
                ubtbStats.s1InvalidatedEntries++;
                oldEntryIter->valid = false;
            }
        } else if (oldEntryIter == ubtb.end() && takenEntry.valid) {
            ubtbStats.s1Misses3Taken++;
            /* S0 misses, but S3 predicts taken,
            * generate new entry and replace another using LRU
            */
            UBTBIter toBeReplacedIter;
            // First try to find an invalid entry in the set
            bool foundInvalidEntry = false;

            for (auto it = rangeBegin; it != rangeEnd; ++it) {
                if (!it->valid) {
                    toBeReplacedIter = it;
                    foundInvalidEntry = true;
                    break;
                }
            }

            // If no invalid entry found, use LRU policy
            // TODO: consider using LRU only among the entries with the least confidence(smallest uctr)
            if (!foundInvalidEntry) {
                // Find the least recently used entry
                toBeReplacedIter = std::min_element(
                    rangeBegin, rangeEnd,
                    [](const TickedUBTBEntry &a, const TickedUBTBEntry &b) {
                        return a.tick < b.tick;
                    });
            }

            // Replace the entry with the new prediction
            replaceOldEntry(toBeReplacedIter, takenEntry, startAddr, asidHash);

        } else if (oldEntryIter != ubtb.end() && takenEntry.valid) {
            ubtbStats.s1Hits3Taken++;
            // both S0 and S3 predict taken
            if (oldEntryIter->branch.pc != takenEntry.branch.pc ||
                oldEntryIter->branch.target != takenEntry.branch.target) {
                // S0 and S3 predict different branch instruction
                updateUCtr(oldEntryIter->uctr, false);
                if (oldEntryIter->uctr == 0) {
                    // replace the old entry with the new one
                    replaceOldEntry(oldEntryIter, takenEntry, startAddr, asidHash);
                }
            } else {
                // S0 and S3 predict the same (brpc and target)
                updateUCtr(oldEntryIter->uctr, true);
            }
        } else {
            ubtbStats.s1Misses3FallThrough++;
            // both S0 and S3 predict fall through, do nothing
        }
}


void
UBTB::update(
    const PredictionUpdateContext &stream, const PreparedUpdate &update)
{
    auto meta = std::static_pointer_cast<UBTBMeta>(stream.predMetas[getComponentIdx()]);
    auto pred_hit_entry = meta->hit_entry;
    // Find the iterator in ubtb that matches pred_hit_entry (by tag and pc)
     // Use BTBEntry instead of BranchInfo; make it invalid when not taken
    const auto &actualBranch = update.outcome.branch;
    const bool actualTaken = update.outcome.valid && update.outcome.taken;
    BTBEntry takenEntry = actualTaken ? BTBEntry(actualBranch) : BTBEntry();
    auto startAddr = stream.getRealStartPC();
    Addr oldtag = getTag(startAddr, stream.asidHash);
    Addr block_end = predictionBlockEnd(startAddr, predictWidth);

    auto [rangeBegin, rangeEnd] = threadRange(stream.tid);
    UBTBIter oldEntryIter = ubtb.end();

    oldEntryIter = meta->hit_entry.valid ?
                    std::find_if(rangeBegin, rangeEnd, [oldtag, startAddr, block_end](const TickedUBTBEntry &e) {
                        return e.valid && e.tag == oldtag &&
                               e.branch.pc >= startAddr && e.branch.pc < block_end;
                    }) : rangeEnd;
    if (oldEntryIter == rangeEnd) {
        oldEntryIter = ubtb.end();
    }

    if (actualTaken) {
        if (!pred_hit_entry.valid || pred_hit_entry.branch.pc != actualBranch.pc) {
            DPRINTF(UBTB, "update miss detected, pc %#lx, predTick %lu\n",
                    actualBranch.pc, stream.predTick);
            ubtbStats.updateMiss++;
        }else {
            ubtbStats.updateHit++;
        }
    }

    // Verify uBTB state
    assert(ubtb.size() <= numEntries);
    if (!usingS3Pred) {
        updateNewEntry(oldEntryIter, takenEntry, startAddr, stream.tid,
                       stream.asidHash);
    }
}

void
UBTB::commitBranch(const PredictionUpdateContext &context,
                   const BranchOutcome &outcome)
{
    auto meta = std::static_pointer_cast<UBTBMeta>(
        context.predMetas[getComponentIdx()]);
    auto &hit_entry = meta->hit_entry;
    auto pc = outcome.branch.pc;
    auto npc = outcome.branch.target;
    bool this_branch_hit = hit_entry.branch.pc == pc;

    bool this_branch_taken = outcome.taken || !outcome.branch.isCond;
    Addr this_branch_target = npc;
    if (this_branch_hit) {
        ubtbStats.allBranchHits++;
        if (this_branch_taken) {
            ubtbStats.allBranchHitTakens++;
        } else {
            ubtbStats.allBranchHitNotTakens++;
        }
        if (outcome.branch.isCond) {
            ubtbStats.condHits++;
            if (this_branch_taken) {
                ubtbStats.condHitTakens++;
            } else {
                ubtbStats.condHitNotTakens++;
            }
            // TODO: for now we assume uBTB hit means the branch is taken, this might change later
            // bool pred_taken = hit_entry.ctr >= 0;
            if (this_branch_taken) {
                ubtbStats.condPredCorrect++;
            } else {
                ubtbStats.condPredWrong++;
            }
        }
        if (!outcome.branch.isCond) {
            ubtbStats.uncondHits++;
        }
        if (outcome.branch.isIndirect) {
            ubtbStats.indirectHits++;
            Addr pred_target = hit_entry.branch.target;
            if (pred_target == this_branch_target) {
                ubtbStats.indirectPredCorrect++;
            } else {
                ubtbStats.indirectPredWrong++;
            }
        }
        if (outcome.branch.isCall) {
            ubtbStats.callHits++;
        }
        if (outcome.branch.isReturn) {
            ubtbStats.returnHits++;
        }
    } else {
        ubtbStats.allBranchMisses++;
        if (this_branch_taken) {
            ubtbStats.allBranchMissTakens++;
        } else {
            ubtbStats.allBranchMissNotTakens++;
        }
        if (outcome.branch.isCond) {
            ubtbStats.condMisses++;
            if (this_branch_taken) {
                ubtbStats.condMissTakens++;
                ubtbStats.condPredWrong++;
            } else {
                ubtbStats.condMissNotTakens++;
                ubtbStats.condPredCorrect++;
            }
        }
        if (!outcome.branch.isCond) {
            ubtbStats.uncondMisses++;
        }
        if (outcome.branch.isIndirect) {
            ubtbStats.indirectMisses++;
            ubtbStats.indirectPredWrong++;
        }
        if (outcome.branch.isCall) {
            ubtbStats.callMisses++;
        }
        if (outcome.branch.isReturn) {
            ubtbStats.returnMisses++;
        }
    }
}

void
UBTB::recordS1OverrideDetail(OverrideReason reason,
                             bool abtbHit,
                             bool afterSquash)
{
    const int reasonBucket = overrideReasonBucket(reason);
    if (reasonBucket < 0) {
        return;
    }

    ubtbStats.s1OverrideByReason[reasonBucket]++;
    ubtbStats.s1OverrideByReasonAndAbtbHit
        [reasonBucket][boolBucket(abtbHit)]++;
    ubtbStats.s1OverrideByReasonAndAfterSquash
        [reasonBucket][boolBucket(afterSquash)]++;
}

// Initialize uBTB statistics
UBTB::UBTBStats::UBTBStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(predMiss, statistics::units::Count::get(), "misses encountered on prediction"),
      ADD_STAT(predHit, statistics::units::Count::get(), "hits encountered on prediction"),
      ADD_STAT(updateMiss, statistics::units::Count::get(), "misses encountered on update"),
      ADD_STAT(updateHit, statistics::units::Count::get(), "hits encountered on update"),
      ADD_STAT(s3UpdateHits, statistics::units::Count::get(), "hits encountered on S3 update"),
      ADD_STAT(s3UpdateMisses, statistics::units::Count::get(), "misses encountered on S3 update"),

      ADD_STAT(allBranchHits, statistics::units::Count::get(),
               "all types of branches committed that was predicted hit"),
      ADD_STAT(allBranchHitTakens, statistics::units::Count::get(),
               "all types of taken branches committed was that predicted hit"),
      ADD_STAT(allBranchHitNotTakens, statistics::units::Count::get(),
               "all types of not taken branches committed was that predicted hit"),
      ADD_STAT(allBranchMisses, statistics::units::Count::get(),
               "all types of branches committed that was predicted miss"),
      ADD_STAT(allBranchMissTakens, statistics::units::Count::get(),
               "all types of taken branches committed was that predicted miss"),
      ADD_STAT(allBranchMissNotTakens, statistics::units::Count::get(),
               "all types of not taken branches committed was that predicted miss"),
      ADD_STAT(condHits, statistics::units::Count::get(), "conditional branches committed that was predicted hit"),
      ADD_STAT(condHitTakens, statistics::units::Count::get(),
               "taken conditional branches committed was that predicted hit"),
      ADD_STAT(condHitNotTakens, statistics::units::Count::get(),
               "not taken conditional branches committed was that predicted hit"),
      ADD_STAT(condMisses, statistics::units::Count::get(), "conditional branches committed that was predicted miss"),
      ADD_STAT(condMissTakens, statistics::units::Count::get(),
               "taken conditional branches committed was that predicted miss"),
      ADD_STAT(condMissNotTakens, statistics::units::Count::get(),
               "not taken conditional branches committed was that predicted miss"),
      ADD_STAT(condPredCorrect, statistics::units::Count::get(),
               "conditional branches committed was that correctly predicted by btb"),
      ADD_STAT(condPredWrong, statistics::units::Count::get(),
               "conditional branches committed was that mispredicted by btb"),
      ADD_STAT(uncondHits, statistics::units::Count::get(), "unconditional branches committed that was predicted hit"),
      ADD_STAT(uncondMisses, statistics::units::Count::get(),
               "unconditional branches committed that was predicted miss"),
      ADD_STAT(indirectHits, statistics::units::Count::get(), "indirect branches committed that was predicted hit"),
      ADD_STAT(indirectMisses, statistics::units::Count::get(), "indirect branches committed that was predicted miss"),
      ADD_STAT(indirectPredCorrect, statistics::units::Count::get(),
               "indirect branches committed whose target was correctly predicted by btb"),
      ADD_STAT(indirectPredWrong, statistics::units::Count::get(),
               "indirect branches committed whose target was mispredicted by btb"),
      ADD_STAT(callHits, statistics::units::Count::get(), "calls committed that was predicted hit"),
      ADD_STAT(callMisses, statistics::units::Count::get(), "calls committed that was predicted miss"),
      ADD_STAT(returnHits, statistics::units::Count::get(), "returns committed that was predicted hit"),
      ADD_STAT(returnMisses, statistics::units::Count::get(), "returns committed that was predicted miss"),
      ADD_STAT(s1Hits3FallThrough, statistics::units::Count::get(), "s1 hits s3 predicted fall through"),
      ADD_STAT(s1Misses3Taken, statistics::units::Count::get(), "s1 misses s3 predicted taken"),
      ADD_STAT(s1Hits3Taken, statistics::units::Count::get(), "s1 hits s3 predicted taken"),
      ADD_STAT(s1Misses3FallThrough, statistics::units::Count::get(), "s1 misses s3 predicted fall through"),
      ADD_STAT(s1InvalidatedEntries, statistics::units::Count::get(), "s1 invalidated entries"),
      ADD_STAT(s1OverrideByReason, statistics::units::Count::get(),
               "uBTB-sourced S1 override events bucketed by override reason"),
      ADD_STAT(s1OverrideByReasonAndAbtbHit, statistics::units::Count::get(),
               "uBTB-sourced S1 override events bucketed by override reason and native aBTB hit"),
      ADD_STAT(s1OverrideByReasonAndAfterSquash, statistics::units::Count::get(),
               "uBTB-sourced S1 override events bucketed by override reason "
               "and whether the prediction is the first one after squash "
               "recovery")
{
    s1OverrideByReason.init(NumOverrideReasonBuckets);
    s1OverrideByReasonAndAbtbHit.init(NumOverrideReasonBuckets, NumBoolBuckets);
    s1OverrideByReasonAndAfterSquash.init(NumOverrideReasonBuckets, NumBoolBuckets);

    for (int i = 0; i < NumOverrideReasonBuckets; ++i) {
        s1OverrideByReason.subname(i, OverrideReasonLabels[i]);
        s1OverrideByReasonAndAbtbHit.subname(i, OverrideReasonLabels[i]);
        s1OverrideByReasonAndAfterSquash.subname(i, OverrideReasonLabels[i]);
    }
    for (int i = 0; i < NumBoolBuckets; ++i) {
        s1OverrideByReasonAndAbtbHit.ysubname(i, AbtbHitLabels[i]);
        s1OverrideByReasonAndAfterSquash.ysubname(i, AfterSquashLabels[i]);
    }
}

}  // namespace btb_pred
}  // namespace branch_prediction
}  // namespace gem5
