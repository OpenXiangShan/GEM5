// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_STRUCTURES_XS_MICRO_ARCH_ADAPTER_HH__
#define __MEM_RUBY_STRUCTURES_XS_MICRO_ARCH_ADAPTER_HH__

#include <vector>

#include "base/statistics.hh"
#include "mem/ruby/protocol/CacheRequestType.hh"
#include "params/XSMicroArchAdapter.hh"
#include "sim/clocked_object.hh"

namespace gem5::ruby
{

/** Private L2 issue/array resources. All addresses here are line numbers. */
class XSMicroArchAdapter : public ClockedObject
{
  public:
    explicit XSMicroArchAdapter(const XSMicroArchAdapterParams &p);
    void observe(CacheRequestType type, Addr line);
    Cycles acceptDemand(Addr line);

  private:
    struct DirAccess
    {
        uint64_t cycle = 0;
        unsigned reads = 0;
        bool written = false;
    };
    struct DataAccess
    {
        uint64_t last = 0;
        bool valid = false;
        bool previousCycleUsed = false;
    };
    const bool timeIssue;
    const unsigned slices;
    // Line interleaving places slice bits below bank bits. Masking the line
    // with total banks - 1 yields a unique (bank, slice) pair.
    std::vector<DirAccess> directory;
    std::vector<DataAccess> data;
    std::vector<uint64_t> nextIssue;

    statistics::Scalar dirReadWriteOverlaps;
    statistics::Scalar dataAdjacentOverlaps;
    statistics::Scalar dataSameCycleOverlaps;
    statistics::Scalar demandIssues;
    statistics::Scalar demandDirWriteConflicts;
    statistics::Scalar demandWaitCycles;
};

} // namespace gem5::ruby

#endif // __MEM_RUBY_STRUCTURES_XS_MICRO_ARCH_ADAPTER_HH__
