/*
 * Copyright (c) 2026 XiangShan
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

#ifndef __MEM_CACHE_PREFETCH_STREAM_REGION_HH__
#define __MEM_CACHE_PREFETCH_STREAM_REGION_HH__

#include <cassert>
#include <cstdint>

#include "base/types.hh"

namespace gem5
{
namespace prefetch
{

// Visit exactly the targets packed into each region bitmap so discarded
// blocks never enter the address filters or prefetch statistics.
template <class Visit, class Emit>
void
forEachStreamRegion(Addr start, unsigned degree, unsigned block_size,
                    unsigned region_size, bool allow_cross_region,
                    Visit visit, Emit emit)
{
    assert(block_size && region_size && region_size % block_size == 0);
    assert(region_size / block_size <= 64);
    assert(start % block_size == 0);
    Addr region = start / region_size;
    uint64_t bits = 0;
    for (unsigned i = 0; i < degree; ++i) {
        const Addr target = start + Addr(i) * block_size;
        const Addr target_region = target / region_size;
        if (target_region != region) {
            emit(region, bits);
            if (!allow_cross_region)
                return;
            region = target_region;
            bits = 0;
        }
        visit(target);
        bits |= uint64_t(1) << ((target % region_size) / block_size);
    }
    if (bits)
        emit(region, bits);
}

} // namespace prefetch
} // namespace gem5

#endif
