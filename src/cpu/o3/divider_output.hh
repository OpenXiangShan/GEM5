/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __CPU_O3_DIVIDER_OUTPUT_HH__
#define __CPU_O3_DIVIDER_OUTPUT_HH__

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <optional>
#include <vector>

#include "base/types.hh"
#include "cpu/inst_seq.hh"

namespace gem5::o3
{

struct DivResOwner
{
    ThreadID tid = 0;
    InstSeqNum seqNum = 0;
    uint64_t generation = 0;
    int port = -1;

    explicit operator bool() const { return generation != 0; }

    bool operator==(const DivResOwner &other) const
    {
        return tid == other.tid && seqNum == other.seqNum &&
               generation == other.generation && port == other.port;
    }
};

/**
 * Token and absolute-cycle writeback calendar for one shared issue port.
 *
 * Models XiangShan kunminghu-v3 shared divider output arbitration:
 * - IntDiv (DivUnit/SRT16Divider + IssueQueue.scala): pre-reserves its
 *   native writeback cycle at D-3 so a conflicting 1-cycle ALU yields.
 * - FloatDiv/FloatSqrt (FDivSqrtFlt + FltRegionModule + WbFuBusyTable):
 *   probes the single target writeback slot at D-2 (matching RTL's
 *   outValidAhead3Cycle && !fpWbFuBusyTableRead.head(4)) and retries
 *   passively cycle-by-cycle on conflict without blocking fixed-latency
 *   siblings.
 */
class DividerOutput
{
  public:
    static constexpr unsigned GrantLead = 2;
    static constexpr unsigned IntReserveLead = 3;

    struct Decision
    {
        bool preReserved = false;
        bool nativeConflict = false;
        std::optional<uint64_t> grantedCycle;
    };

    bool tokenBusy() const { return bool(token); }
    DivResOwner tokenOwner() const { return token; }
    bool portLocked() const { return bool(wholePort); }
    bool hasPending() const { return pending.has_value(); }

    bool isDrained() const
    {
        return !token && !wholePort && !pending && calendar.empty();
    }

    bool acquire(const DivResOwner &owner)
    {
        if (token || wholePort) {
            return false;
        }
        assert(owner);
        token = owner;
        return true;
    }

    bool canReserve(uint64_t cycle, bool lock_port = false) const
    {
        return !wholePort && (!lock_port || !token) && !find(cycle);
    }

    bool reserve(uint64_t cycle, const DivResOwner &owner, bool lock_port)
    {
        if (!canReserve(cycle, lock_port)) {
            return false;
        }
        assert(owner);
        calendar.push_back({cycle, owner});
        if (lock_port) {
            wholePort = owner;
        }
        return true;
    }

    bool request(const DivResOwner &owner, uint64_t native_cycle, bool is_int)
    {
        if (!owner || !(token == owner) || pending) {
            return false;
        }
        pending.emplace(Pending{native_cycle, is_int, false});
        return true;
    }

    uint64_t probeCycle() const
    {
        assert(pending);
        return pending->probeCycle;
    }

    /** Call after last cycle's selections have reserved their output slots. */
    Decision arbitrate(uint64_t now)
    {
        Decision result;
        if (!pending) {
            return result;
        }

        const uint64_t target = pending->probeCycle;
        assert(now + GrantLead <= target);
        if (pending->integer && !pending->conflicted &&
            now + IntReserveLead == target) {
            if (!find(target)) {
                calendar.push_back({target, token});
                result.preReserved = true;
            }
        } else if (now + GrantLead == target) {
            const auto *owner = find(target);
            if (!owner || *owner == token) {
                if (!owner) {
                    calendar.push_back({target, token});
                }
                pending.reset();
                result.grantedCycle = target;
            } else {
                if (!pending->conflicted) {
                    pending->conflicted = true;
                    result.nativeConflict = true;
                }
                ++pending->probeCycle;
            }
        }
        return result;
    }

    bool owns(uint64_t cycle, const DivResOwner &owner) const
    {
        const auto *existing = find(cycle);
        return existing && *existing == owner;
    }

    /** Remove exactly this attempt, including any pending grant. */
    bool release(const DivResOwner &owner)
    {
        if (!owner) {
            return false;
        }
        bool released = false;
        if (token == owner) {
            token = {};
            pending.reset();
            released = true;
        }
        if (wholePort == owner) {
            wholePort = {};
            released = true;
        }
        auto first = std::remove_if(
            calendar.begin(), calendar.end(),
            [&](const Entry &entry) { return entry.owner == owner; });
        if (first != calendar.end()) {
            calendar.erase(first, calendar.end());
            released = true;
        }
        return released;
    }

    bool hasYounger(ThreadID tid, InstSeqNum seq) const
    {
        const auto younger = [=](const DivResOwner &owner) {
            return owner && owner.tid == tid && owner.seqNum > seq;
        };
        return younger(token) || younger(wholePort) ||
               std::any_of(calendar.begin(), calendar.end(),
                           [&](const Entry &entry) {
                               return younger(entry.owner);
                           });
    }

  private:
    struct Entry
    {
        uint64_t cycle;
        DivResOwner owner;
    };

    struct Pending
    {
        uint64_t probeCycle;
        bool integer;
        bool conflicted;
    };

    const DivResOwner *find(uint64_t cycle) const
    {
        for (const auto &entry : calendar) {
            if (entry.cycle == cycle) {
                return &entry.owner;
            }
        }
        return nullptr;
    }

    DivResOwner token;
    DivResOwner wholePort;
    std::vector<Entry> calendar;
    std::optional<Pending> pending;
};

}  // namespace gem5::o3

#endif  // __CPU_O3_DIVIDER_OUTPUT_HH__
