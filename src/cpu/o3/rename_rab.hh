/* Copyright (c) 2026. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_O3_RENAME_RAB_HH__
#define __CPU_O3_RENAME_RAB_HH__

#include <cassert>
#include <deque>

#include "cpu/inst_seq.hh"
#include "cpu/reg_class.hh"

namespace gem5
{
namespace o3
{

/** Single-thread RAB. Enqueued mappings precede reservations in program order. */
class RenameRAB
{
  public:
    RenameRAB(unsigned capacity, unsigned width)
        : numEntries(capacity), renameWidth(width) {}

    /** Classify destinations independently of physical register allocation. */
    static bool
    counts(const RegId &reg)
    {
        // Charge destination mappings even when a move reuses its source Preg.
        // Zero, Misc, RMisc, and CC mappings remain in history but do not count.
        switch (reg.classValue()) {
          case IntRegClass:
          case FloatRegClass:
          case VecRegClass:
          case VecElemClass:
          case VecPredRegClass:
            return true;
          default:
            return false;
        }
    }

    bool fitsWritePorts(unsigned writes) const
    {
        return !numEntries || writes <= renameWidth;
    }

    bool canReserve(unsigned mappings) const
    {
        return !numEntries || mappings <= numEntries - entries.size();
    }

    void reserve(InstSeqNum seq, unsigned mappings)
    {
        assert(numEntries && canReserve(mappings));
        assert(entries.empty() || entries.back() <= seq);
        entries.insert(entries.end(), mappings, seq);
    }

    void enqueue(InstSeqNum seq, unsigned mappings)
    {
        if (!numEntries) {
            // Unlimited mode tracks occupancy starting at ROB insertion.
            entries.insert(entries.end(), mappings, seq);
        } else if (mappings) {
            assert(mappings <= reserved());
            assert(entries[occupiedMappings] == seq);
            assert(entries[occupiedMappings + mappings - 1] == seq);
        }
        occupiedMappings += mappings;
    }

    void commitThrough(InstSeqNum seq)
    {
        while (occupiedMappings && entries.front() <= seq) {
            entries.pop_front();
            --occupiedMappings;
        }
    }

    void squashAfter(InstSeqNum seq)
    {
        while (!entries.empty() && entries.back() > seq)
            entries.pop_back();
        if (occupiedMappings > entries.size())
            occupiedMappings = entries.size();
    }

    unsigned occupancy() const { return occupiedMappings; }
    unsigned reserved() const { return entries.size() - occupiedMappings; }
    unsigned capacity() const { return numEntries; }

  private:
    const unsigned numEntries;
    const unsigned renameWidth;
    std::deque<InstSeqNum> entries;
    unsigned occupiedMappings = 0;
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_RENAME_RAB_HH__
