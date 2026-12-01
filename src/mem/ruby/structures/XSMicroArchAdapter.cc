// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/structures/XSMicroArchAdapter.hh"

#include <algorithm>

#include "base/intmath.hh"
#include "base/logging.hh"

namespace gem5::ruby
{

XSMicroArchAdapter::XSMicroArchAdapter(const XSMicroArchAdapterParams &p)
    : ClockedObject(p), timeIssue(p.time_demand_issue), slices(p.slices),
      ADD_STAT(dirReadWriteOverlaps, statistics::units::Count::get(),
               "Directory reads sharing a bank and cycle with a write"),
      ADD_STAT(dataAdjacentOverlaps, statistics::units::Count::get(),
               "Data accesses to a bank also accessed the previous cycle"),
      ADD_STAT(dataSameCycleOverlaps, statistics::units::Count::get(),
               "Additional data accesses to the same bank in the same cycle"),
      ADD_STAT(demandIssues, statistics::units::Count::get(),
               "New demand reads and upgrades admitted by CHI"),
      ADD_STAT(demandDirWriteConflicts, statistics::units::Count::get(),
               "New demands arriving after a write to their directory bank "
               "in the same cycle"),
      ADD_STAT(demandWaitCycles, statistics::units::Cycle::get(),
               "Total projected wait for a demand issue slot")
{
    fatal_if(!isPowerOf2(slices) || !isPowerOf2(p.dir_banks) ||
             !isPowerOf2(p.data_banks),
             "%s: slices and banks must be powers of two", name());
    directory.resize(size_t(slices) * p.dir_banks);
    data.resize(size_t(slices) * p.data_banks);
    nextIssue.resize(slices);
}

void
XSMicroArchAdapter::observe(CacheRequestType type, Addr line)
{
    const uint64_t now = curCycle();
    if (type == CacheRequestType_TagArrayRead ||
        type == CacheRequestType_TagArrayWrite) {
        auto &bank = directory[line & (directory.size() - 1)];
        if (bank.cycle != now)
            bank = {now, 0, false};
        if (type == CacheRequestType_TagArrayRead) {
            ++bank.reads;
            if (bank.written)
                ++dirReadWriteOverlaps;
        } else if (!bank.written) {
            // Count same-cycle reads even when Ruby schedules the write last.
            dirReadWriteOverlaps += bank.reads;
            bank.written = true;
        }
    } else if (type == CacheRequestType_DataArrayRead ||
               type == CacheRequestType_DataArrayWrite) {
        auto &bank = data[line & (data.size() - 1)];
        if (bank.valid && bank.last == now) {
            ++dataSameCycleOverlaps;
        } else {
            bank.previousCycleUsed = bank.valid && now - bank.last == 1;
            bank.valid = true;
            bank.last = now;
        }
        if (bank.previousCycleUsed)
            ++dataAdjacentOverlaps;
    }
}

Cycles
XSMicroArchAdapter::acceptDemand(Addr line)
{
    const uint64_t now = curCycle();
    auto &next = nextIssue[line & (slices - 1)];
    const auto &bank = directory[line & (directory.size() - 1)];
    const bool writeConflict = bank.cycle == now && bank.written;
    if (writeConflict)
        ++demandDirWriteConflicts;
    // Give an already issued write priority at request admission. CHI still
    // schedules the actual tag lookup, snoops and completions independently.
    const uint64_t issue = std::max(now + writeConflict, next);
    next = issue + 1;
    ++demandIssues;
    demandWaitCycles += issue - now;
    return Cycles(timeIssue ? issue - now : 0);
}

} // namespace gem5::ruby
