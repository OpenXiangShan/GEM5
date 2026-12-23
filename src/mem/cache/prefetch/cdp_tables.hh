/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_CACHE_PREFETCH_CDP_TABLES_HH__
#define __MEM_CACHE_PREFETCH_CDP_TABLES_HH__

#include <algorithm>
#include <array>
#include <cstdint>

namespace gem5::prefetch::cdp_rtl
{

// CDP.scala uses utility.setplru. There is no invalid-way preference.
class PLRU4
{
    std::array<bool, 3> bits{};

  public:
    unsigned victim() const
    {
        return bits[0] ? 2 + unsigned(bits[2]) : unsigned(bits[1]);
    }

    void touch(unsigned way)
    {
        bits[0] = way < 2;
        bits[way < 2 ? 1 : 2] = !(way & 1);
    }
};

// utility.FastArbiter remembers losing inputs from its last accepted grant.
class TrainArbiter
{
    uint64_t pending = 0;
    uint64_t grantMask = 0;

  public:
    uint64_t select(uint64_t valid) const
    {
        if (!valid)
            return 0;
        const uint64_t waiting = grantMask & pending;
        const uint64_t remembered = waiting & -waiting;
        const uint64_t chosen = (remembered & valid) ? remembered :
                                valid & -valid;
        return chosen;
    }

    void accept(uint64_t valid, uint64_t chosen)
    {
        pending = valid & ~chosen;
        grantMask = ~(chosen | (chosen - 1));
    }

    uint64_t choose(uint64_t valid)
    {
        const auto chosen = select(valid);
        if (chosen)
            accept(valid, chosen);
        return chosen;
    }
};

// utility.TwoLevelRRArbiter: two eight-input FastArbiters, high half first.
class SendArbiter
{
    TrainArbiter low;
    TrainArbiter high;
    bool selectLow = false;

  public:
    uint16_t select(uint16_t valid) const
    {
        const auto lo = valid & 255;
        const auto hi = valid >> 8;
        const bool use_low = lo && (!hi || selectLow);
        return use_low ? low.select(lo) : high.select(hi) << 8;
    }

    void accept(uint16_t valid, uint16_t chosen)
    {
        const auto lo = valid & 255;
        const auto hi = valid >> 8;
        if (chosen & 255) {
            low.accept(lo, chosen & 255);
            selectLow = !hi;
        } else {
            high.accept(hi, chosen >> 8);
            selectLow = lo;
        }
    }
};

class TranslationPort
{
    uint64_t lastCycle = ~uint64_t(0);

  public:
    bool grant(uint64_t cycle, bool higher_priority_pending = false)
    {
        if (higher_priority_pending || lastCycle == cycle)
            return false;
        lastCycle = cycle;
        return true;
    }
};

struct QueueAdmission
{
    unsigned committed;
    unsigned notReady;
    unsigned prefixLost;
};

inline QueueAdmission
queueAdmission(unsigned occupied, unsigned valid, unsigned ports)
{
    // utility.MIMOQueue advances enq_ptr only when its final input fires.
    // A ready prefix can write free RAM slots without making them visible.
    const unsigned fired = std::min(8 - occupied, valid);
    const bool commit = valid == ports && fired == ports;
    return {commit ? fired : 0, valid - fired, commit ? 0 : fired};
}

inline uint64_t
fold(uint64_t value, unsigned width)
{
    uint64_t result = 0;
    const uint64_t mask = (uint64_t(1) << width) - 1;
    while (value) {
        result ^= value & mask;
        value >>= width;
    }
    return result;
}

inline uint64_t
degreeAddress(uint64_t pointer, unsigned line)
{
    // Both DetectPipeline output and degreeBuf addition are 50-bit UInts.
    return (pointer + uint64_t(line) * 64) & ((uint64_t(1) << 50) - 1);
}

struct VpnKey
{
    unsigned set;
    unsigned sub;
    uint16_t tag;

    static VpnKey decode(uint64_t addr)
    {
        // The KMHv3 L2 carries 50 VA bits (Sv48x4 GPA width).
        const uint64_t vpn = (addr & ((uint64_t(1) << 50) - 1)) >> 21;
        return {unsigned(((vpn >> 2) & 3) ^ fold(vpn >> 4, 2)),
                unsigned((vpn & 3) ^ fold(vpn >> 2, 2)),
                uint16_t(fold(vpn >> 4, 10))};
    }

    bool sameMain(const VpnKey &other) const
    {
        return set == other.set && tag == other.tag;
    }
};

class VpnTable
{
  public:
    struct Meta
    {
        bool valid = false;
        bool hot = false;
        uint16_t count = 0;
        uint16_t previous = 0;
    };
    struct Entry
    {
        uint16_t tag = 0;
        std::array<Meta, 4> sub{};

        bool valid() const
        {
            for (const auto &s : sub) {
                if (s.valid)
                    return true;
            }
            return false;
        }
    };
    enum class Allocation { Main, Sub, None };
    struct Update
    {
        VpnKey key;
        unsigned way;
        bool hitCdp;
        Allocation allocation;
    };

  private:
    std::array<std::array<Entry, 4>, 4> sets{};
    std::array<PLRU4, 4> plru{};

  public:
    const Meta *lookup(VpnKey key) const
    {
        for (const auto &e : sets[key.set]) {
            if (e.tag == key.tag && e.sub[key.sub].valid)
                return &e.sub[key.sub];
        }
        return nullptr;
    }

    Update prepare(VpnKey key, bool hit_cdp) const
    {
        for (unsigned w = 0; w < 4; ++w) {
            const auto &e = sets[key.set][w];
            if (e.valid() && e.tag == key.tag) {
                return {key, w, hit_cdp, e.sub[key.sub].valid ?
                        Allocation::None : Allocation::Sub};
            }
        }
        return {key, plru[key.set].victim(), hit_cdp, Allocation::Main};
    }

    void selectVictim(Update &u) const
    {
        if (u.allocation == Allocation::Main)
            u.way = plru[u.key.set].victim();
    }

    void apply(const Update &u)
    {
        auto &e = sets[u.key.set][u.way];
        if (u.allocation == Allocation::Main) {
            e = Entry{};
            e.tag = u.key.tag;
        }
        auto &m = e.sub[u.key.sub];
        if (u.allocation != Allocation::None)
            m = Meta{};
        m.valid = true;
        // UInt(counterBits.W) wraps, rather than saturating.
        m.count = (m.count + (u.hitCdp ? 4 : 1)) & 1023;
    }

    void touch(const Update &u) { plru[u.key.set].touch(u.way); }

    void refresh()
    {
        for (auto &set : sets) {
            for (auto &e : set) {
                for (auto &m : e.sub) {
                    const unsigned next = (13 * m.count + 3 * m.previous) >> 4;
                    m.count = 0;
                    m.previous = next & 1023;
                    m.hot = next > 2;
                }
            }
        }
    }
};

class FilterTable
{
  public:
    struct Entry
    {
        bool valid = false;
        uint64_t tag = 0;
        std::array<uint8_t, 64> counters{};
    };
    struct Result
    {
        bool hit;
        bool drop;
    };
    using Snapshot = std::array<Entry, 4>;
    struct Update
    {
        unsigned set;
        unsigned way;
        bool write;
        bool evict;
        Entry entry;
    };

  private:
    std::array<std::array<Entry, 4>, 64> sets{};
    std::array<PLRU4, 64> plru{};

  public:
    static unsigned index(uint64_t addr) { return (addr >> 18) & 63; }
    static unsigned offset(uint64_t addr) { return (addr >> 12) & 63; }
    static uint64_t tag(uint64_t addr) { return (addr >> 24) & 0xffffff; }

    Result query(uint64_t addr) const
    {
        for (const auto &e : sets[index(addr)]) {
            if (e.valid && e.tag == tag(addr))
                return {true, e.counters[offset(addr)] == 3};
        }
        return {false, false};
    }

    Snapshot read(uint64_t addr) const { return sets[index(addr)]; }

    Update prepare(uint64_t addr, bool used, const Snapshot &snapshot) const
    {
        const unsigned s = index(addr), o = offset(addr);
        unsigned w = plru[s].victim();
        bool hit = false;
        for (unsigned i = 0; i < 4; ++i) {
            if (snapshot[i].valid && snapshot[i].tag == tag(addr)) {
                hit = true;
                w = i;
                break;
            }
        }
        auto e = snapshot[w];
        const bool evict = !hit && e.valid && !used;
        if (!hit) {
            e.counters.fill(2);
            e.tag = tag(addr);
            e.valid = true;
        }
        auto &counter = e.counters[o];
        if (used) {
            if (counter)
                --counter;
        } else if (counter < 3) {
            ++counter;
        }
        // A useful hit that misses the table does not allocate.
        return {s, w, hit || !used, evict, e};
    }

    void apply(const Update &u)
    {
        if (u.write) {
            sets[u.set][u.way] = u.entry;
            plru[u.set].touch(u.way);
        }
    }
};

} // namespace gem5::prefetch::cdp_rtl

#endif // __MEM_CACHE_PREFETCH_CDP_TABLES_HH__
