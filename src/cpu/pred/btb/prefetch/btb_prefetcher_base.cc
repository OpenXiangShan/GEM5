/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

#include <algorithm>

#include "cpu/pred/btb/prefetch/btb_predecoder.hh"

#ifdef UNIT_TEST
#include <stdexcept>

#else
#include "base/logging.hh"

#endif

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

bool
BaseBtbPrefetcher::containsValidBranchPC(
    const std::vector<BTBEntry> &entries, Addr pc)
{
    return std::any_of(entries.begin(), entries.end(),
                       [pc](const BTBEntry &entry) {
                           return entry.valid && entry.branch.pc == pc;
                       });
}

size_t
BaseBtbPrefetcher::finalizeS3SideSupply(
    std::vector<BTBEntry> &mbtbEntries, size_t initialSize)
{
    if (mbtbEntries.size() <= initialSize) {
        return 0;
    }
    const size_t supplied = mbtbEntries.size() - initialSize;
    ++stats.hitsS3;
    stats.branchesSuppliedS3 += supplied;
    std::sort(mbtbEntries.begin(), mbtbEntries.end(),
              [](const BTBEntry &a, const BTBEntry &b) {
                  return a.branch.pc < b.branch.pc;
              });
    return supplied;
}

void
BaseBtbPrefetcher::rejectInvalidConfig(bool invalid, const char *message)
{
#ifdef UNIT_TEST
    if (invalid) {
        throw std::invalid_argument(message);
    }
#else
    fatal_if(invalid, "%s", message);
#endif
}

uint64_t
BaseSpatialBtbPrefetcher::computeAuxAdaptationBytes() const
{
    return rvcSync ? BtbPredecoder::rvcPhaseTableHardwareBytes() : 0;
}

#ifndef UNIT_TEST
BaseBtbPrefetcher::BaseBtbPrefetcher(const Params &p)
    : ClockedObject(p), stats(this), predictWidth(64)
{
}

BaseSpatialBtbPrefetcher::BaseSpatialBtbPrefetcher(const Params &p)
    : BaseBtbPrefetcher(p), rvcSync(p.predecode_rvc_sync),
      tracePredecodeMode(p.trace_predecode_mode),
      tracePrescanMaxInsts(p.trace_prescan_max_insts)
{
    fatal_if(tracePredecodeMode != "static_prescan" &&
             tracePredecodeMode != "online_seen",
             "Invalid BTB trace predecode mode: %s", tracePredecodeMode);
}

BtbPrefetchStats::BtbPrefetchStats(statistics::Group *parent)
    : statistics::Group(parent, "btbPrefetch"),
      ADD_STAT(lookupsS1, statistics::units::Count::get(),
               "S1 BTB prefetch side-buffer lookups"),
      ADD_STAT(hitsS1, statistics::units::Count::get(),
               "S1 BTB prefetch side-buffer hits"),
      ADD_STAT(lookupsS3, statistics::units::Count::get(),
               "S3 BTB prefetch side-buffer lookups"),
      ADD_STAT(hitsS3, statistics::units::Count::get(),
               "S3 BTB prefetch side-buffer hits"),
      ADD_STAT(branchesSuppliedS3, statistics::units::Count::get(),
               "Missing branches supplied at S3 by BTB prefetch side buffer"),
      ADD_STAT(linesScanned, statistics::units::Count::get(),
               "64B instruction cache lines predecoded/scanned"),
      ADD_STAT(branchesDecoded, statistics::units::Count::get(),
               "Static branches decoded from scanned cache lines"),
      ADD_STAT(branchesAdmitted, statistics::units::Count::get(),
               "Branches admitted to the prefetch buffer or BTB"),
      ADD_STAT(branchesFilteredOut, statistics::units::Count::get(),
               "Branches rejected by type or bias filter"),
      ADD_STAT(sideBufferInserts, statistics::units::Count::get(),
               "Entries inserted into BTB side/prefetch buffers"),
      ADD_STAT(sideBufferEvicts, statistics::units::Count::get(),
               "Valid entries evicted from BTB side/prefetch buffers"),
      ADD_STAT(promotionsToMbtb, statistics::units::Count::get(),
               "Prefetched entries inserted or promoted into MBTB"),
      ADD_STAT(promotionsToUbtb, statistics::units::Count::get(),
               "Prefetched entries promoted into UBTB"),
      ADD_STAT(instPrefetchRequests, statistics::units::Count::get(),
               "Instruction line prefetches or probes requested"),
      ADD_STAT(instPrefetchAccepted, statistics::units::Count::get(),
               "Instruction line prefetches/probes accepted by Fetch"),
      ADD_STAT(ftqEarlyRescues, statistics::units::Count::get(),
               "In-flight FTQ entries rescued early upon predecode return"),
      ADD_STAT(bpuProbeStallCycles, statistics::units::Count::get(),
               "Cycles BPU stalled waiting for reactive BTB-miss probe"),
      ADD_STAT(redundantArrivals, statistics::units::Count::get(),
               "Prefetched entries already resident in the target BTB"),
      ADD_STAT(chainInits, statistics::units::Count::get(),
               "Chained BTB prefetch sequences initiated"),
      ADD_STAT(chainSteps, statistics::units::Count::get(),
               "Chained BTB prefetch steps advanced"),
      ADD_STAT(backingStoreReads, statistics::units::Count::get(),
               "Virtualized L2 or Markov backing-store read accesses"),
      ADD_STAT(backingStoreWrites, statistics::units::Count::get(),
               "Virtualized L2 or Markov backing-store write/train accesses"),
      ADD_STAT(backingStoreBranchesTruncated, statistics::units::Count::get(),
               "Phantom branches omitted by real L2 encoding"),
      ADD_STAT(falseBranchesInvalidated, statistics::units::Count::get(),
               "Mismatched branches invalidated on predecode squash"),
      ADD_STAT(demandWaitersDropped, statistics::units::Count::get(),
               "L1I demand fill waiters evicted at capacity"),
      ADD_STAT(storageBytes, statistics::units::Byte::get(),
               "Configured dedicated hardware storage in bytes"),
      ADD_STAT(auxAdaptationBytes, statistics::units::Byte::get(),
               "Kunminghu V3 and RVC auxiliary storage in bytes")
{
}

void
BtbPrefetchStats::resetStats()
{
    statistics::Group::resetStats();
    storageBytes = configuredStorageBytes;
    auxAdaptationBytes = configuredAuxBytes;
}

#else
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred
