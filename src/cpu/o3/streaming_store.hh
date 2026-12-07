/*
 * Copyright (c) 2026
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_O3_STREAMING_STORE_HH__
#define __CPU_O3_STREAMING_STORE_HH__

#include <algorithm>

namespace gem5::o3
{

/** Coverage-based stream confidence; addresses need not be consecutive. */
class StreamingStoreDetector
{
  private:
    unsigned goodLimit;
    unsigned badLimit;
    unsigned l3GoodLimit;
    unsigned good = 0;
    unsigned bad = 0;

  public:
    explicit StreamingStoreDetector(unsigned good_limit = 4,
                                    unsigned bad_limit = 8,
                                    unsigned l3_good_limit = 0)
        : goodLimit(good_limit), badLimit(bad_limit),
          l3GoodLimit(l3_good_limit)
    {}

    bool active() const { return good >= goodLimit; }

    bool l3Active() const
    {
        return active() && l3GoodLimit && good >= l3GoodLimit;
    }

    void reset() { good = bad = 0; }

    // Observe once when freezing an eviction, never on a retry.
    void observe(bool full_line)
    {
        if (full_line) {
            if (good < std::max(goodLimit, l3GoodLimit))
                ++good;
        } else if (++bad >= badLimit) {
            reset();
        }
    }

    void acceptedStream() { bad = 0; }
};

} // namespace gem5::o3

#endif // __CPU_O3_STREAMING_STORE_HH__
