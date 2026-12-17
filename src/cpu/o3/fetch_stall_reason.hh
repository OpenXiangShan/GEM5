/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_O3_FETCH_STALL_REASON_HH__
#define __CPU_O3_FETCH_STALL_REASON_HH__

#include <vector>

#include "cpu/o3/comm.hh"

namespace gem5::o3
{

/** Select Fetch attribution for the group actually available to Decode. */
inline void
decodeFetchStallReasons(std::vector<StallReason> &result,
                       const std::vector<StallReason> &normal,
                       bool normal_consumed,
                       const std::vector<StallReason> *buffered,
                       unsigned consumed, unsigned remaining, unsigned width)
{
    result.assign(width, StallReason::OtherFetchStall);
    for (unsigned lane = 0; lane < width; ++lane) {
        if (buffered) {
            if (lane < remaining) {
                result[lane] = StallReason::NoStall;
                continue;
            }
            // A partially consumed or squashed group must not reuse its old
            // occupied lanes as NoStall in the next Decode cycle.
            const unsigned source = consumed + lane;
            result[lane] = source < buffered->size() &&
                                   (*buffered)[source] != StallReason::NoStall ?
                               (*buffered)[source] :
                               StallReason::FetchFragStall;
        } else if (!normal_consumed && lane < normal.size() &&
                   normal[lane] != StallReason::NoStall) {
            result[lane] = normal[lane];
        }
    }
}

} // namespace gem5::o3

#endif // __CPU_O3_FETCH_STALL_REASON_HH__
