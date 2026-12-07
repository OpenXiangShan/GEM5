/*
 * Copyright (c) 2026
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_CACHE_MSHR_RESERVATION_HH__
#define __MEM_CACHE_MSHR_RESERVATION_HH__

#include <cassert>
#include <vector>

namespace gem5
{

/** Fixed demand-only IDs, including slots retained by refill timing. */
class MSHRReservation
{
  private:
    enum class State { Free, Allocated, Held };
    std::vector<State> slots;
    const unsigned demandReserve;
    unsigned storeMisses = 0;

  public:
    MSHRReservation(unsigned entries, unsigned demand_reserve)
        : slots(entries, State::Free), demandReserve(demand_reserve)
    {
        assert(demandReserve <= entries);
    }

    int findFree(bool prefetch, bool borrow_reserved = false) const
    {
        const unsigned first = prefetch && !borrow_reserved ? demandReserve : 0;
        for (unsigned i = first; i < slots.size(); ++i) {
            if (slots[i] == State::Free)
                return i;
        }
        return -1;
    }

    void allocate(unsigned id)
    {
        assert(slots.at(id) == State::Free);
        slots[id] = State::Allocated;
    }

    void hold(unsigned id)
    {
        assert(slots.at(id) == State::Allocated);
        slots[id] = State::Held;
    }

    void deallocate(unsigned id)
    {
        assert(slots.at(id) != State::Free);
        if (slots[id] != State::Held)
            slots[id] = State::Free;
    }

    void releaseHeld(unsigned id)
    {
        assert(slots.at(id) == State::Held);
        slots[id] = State::Free;
    }

    void observeDemandMiss(bool write)
    {
        // Match MissQueue's 10-bit source_except_load_cnt, threshold 8.
        storeMisses = write ? (storeMisses + 1) & 1023 : 0;
    }

    bool canBorrowReserved(bool lq_empty) const { return storeMisses >= 8 && lq_empty; }
};

}  // namespace gem5

#endif  // __MEM_CACHE_MSHR_RESERVATION_HH__
