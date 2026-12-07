/*
 * Copyright (c) 2026
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_O3_STREAMING_STORE_HH__
#define __CPU_O3_STREAMING_STORE_HH__

#include <cstdint>

namespace gem5::o3
{

/** Coverage-based stream confidence; addresses need not be consecutive. */
class StreamingStoreDetector
{
  private:
    unsigned goodLimit;
    unsigned badLimit;
    unsigned good = 0;
    unsigned bad = 0;
    uint64_t l3Limit;
    uint64_t l2Offloads = 0;

  public:
    explicit StreamingStoreDetector(unsigned good_limit = 4,
                                    unsigned bad_limit = 8,
                                    uint64_t l3_threshold_lines = 0)
        : goodLimit(good_limit), badLimit(bad_limit),
          l3Limit(l3_threshold_lines)
    {}

    bool active() const { return good >= goodLimit; }

    bool l3Active() const
    {
        return active() && l3Limit && l2Offloads >= l3Limit;
    }

    void reset() { good = bad = 0; l2Offloads = 0; }

    // Observe once when freezing an eviction, never on a retry.
    void observe(bool full_line)
    {
        if (full_line) {
            if (good < goodLimit)
                ++good;
        } else if (++bad >= badLimit) {
            reset();
        }
    }

    void acceptedStream() { bad = 0; }

    // Advance only after a full-line target-L2 offload is accepted. Tag hits
    // in L1, eviction training and rejected sends do not train the L3 stage.
    void acceptedL2Offload()
    {
        acceptedStream();
        if (l2Offloads < l3Limit)
            ++l2Offloads;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_STREAMING_STORE_HH__
