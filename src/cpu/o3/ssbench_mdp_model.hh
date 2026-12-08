/* Copyright (c) 2026. All rights reserved. */
#ifndef __CPU_O3_SSBENCH_MDP_MODEL_HH__
#define __CPU_O3_SSBENCH_MDP_MODEL_HH__

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace gem5 { namespace o3 {

/** SSBench Table II counter/organization model, independent of pipeline glue. */
class SSBenchMDPModel
{
  public:
    enum class Kind { Off, Intel, Zen5, Apple, XS };
    struct Counter
    {
        int upd0t, upd1f, upd0f, upd1t, bnd, ovf, unf, ths;
        bool predicts(int c) const { return c > ths; }
        int update(int c, bool dependent) const
        {
            const bool prediction = predicts(c);
            c += dependent ? (prediction ? upd1t : upd0f) :
                             (prediction ? upd1f : upd0t);
            // All supported profiles saturate at both bounds.
            return std::clamp(c, 0, bnd);
        }
    };
    struct Entry
    {
        uint64_t load = 0, store = 0;
        int counter = 0;
        bool valid = false;
    };
    struct Update
    {
        bool allocated = false, evicted = false, activeVictim = false;
        bool sameLoadVictim = false, activated = false, demoted = false;
    };

    static Kind parse(const std::string &s)
    {
        if (s == "off") return Kind::Off;
        if (s == "intel_ls") return Kind::Intel;
        if (s == "amd_zen5_ls") return Kind::Zen5;
        if (s == "apple_sls") return Kind::Apple;
        if (s == "xs_sl_conf") return Kind::XS;
        throw std::invalid_argument("Unknown SSBench MDP profile: " + s);
    }
    explicit SSBenchMDPModel(Kind k, unsigned capacity = 0,
                             int threshold = -1, bool decay = true,
                             unsigned shift = 0, unsigned way_count = 0)
        : kind(k), thresholdOverride(threshold), decayEnabled(decay),
          indexShift(shift)
    {
        const unsigned count = capacity ? capacity : k == Kind::Off ? 0 : k == Kind::Intel ? 512 :
                               k == Kind::Zen5 ? 64 : k == Kind::Apple ? 65 : 256;
        ways = k == Kind::Zen5 ? 4 : k == Kind::Apple ? count :
               k == Kind::XS ? (way_count ? way_count : 4) : 1;
        entries.resize(count);
        order.resize(count / ways);
        for (auto &set : order)
            for (unsigned w = 0; w < ways; ++w) set.push_back(w);
    }
    bool enabled() const { return kind != Kind::Off; }
    bool pairs() const { return kind == Kind::Apple || kind == Kind::XS; }
    bool physicalIP() const { return kind == Kind::Zen5; }
    Counter profile() const
    {
        if (kind == Kind::Intel) return {0, -1, 15, 14, 15, 1, 0, 0};
        if (kind == Kind::Zen5) return {0, -1, 14, 16, 60, 1, 0, 28};
        if (kind == Kind::XS)
            return {0, decayEnabled ? -1 : 0, 2, 1, 3, 1, 0,
                    thresholdOverride >= 0 ? thresholdOverride : 1};
        return {0, -1, 3, 1, 7, 1, 0, 0};
    }
    static uint16_t zenHash(uint64_t pc)
    {
        return (pc ^ (pc >> 12) ^ (pc >> 24) ^ (pc >> 36)) & 0xfff;
    }
    static uint16_t appleHash(uint64_t pc)
    {
        // Table II: bits 2..13, XORing 7..12 with 14..19.
        return ((pc >> 2) ^ (((pc >> 14) & 63) << 5)) & 0xfff;
    }
    unsigned setIndex(uint64_t pc) const
    {
        if (kind == Kind::Intel) return (pc >> indexShift) & 511;
        if (kind == Kind::Zen5) return zenHash(pc) & 15;
        if (kind == Kind::XS) return ((pc >> 1) ^ (pc >> 7)) & (order.size() - 1);
        return 0;
    }
    uint64_t loadTag(uint64_t pc) const
    {
        if (kind == Kind::Intel) return 0;
        if (kind == Kind::Zen5) return zenHash(pc) >> 4;
        if (kind == Kind::Apple) return appleHash(pc);
        return pc;
    }
    const Entry *find(uint64_t load, uint64_t store = 0) const
    {
        if (!enabled()) return nullptr;
        const unsigned base = setIndex(load) * ways;
        for (unsigned w = 0; w < ways; ++w) {
            const auto &e = entries[base + w];
            if (e.valid && e.load == loadTag(load) &&
                (!pairs() || e.store == store)) return &e;
        }
        return nullptr;
    }
    bool predict(uint64_t load, uint64_t store = 0)
    {
        const auto *e = find(load, store);
        if (!e) return false;
        const unsigned index = e - entries.data();
        touch(index / ways, index % ways);
        return profile().predicts(e->counter);
    }
    std::vector<uint64_t> producerPCs(uint64_t load)
    {
        std::vector<uint64_t> result;
        const unsigned set = setIndex(load), base = set * ways;
        for (unsigned w = 0; w < ways; ++w) {
            const auto &e = entries[base + w];
            if (e.valid && e.load == loadTag(load) &&
                profile().predicts(e.counter)) {
                result.push_back(e.store);
                touch(set, w);
            }
        }
        return result;
    }
    Update train(uint64_t load, uint64_t store, bool dependent)
    {
        if (!enabled()) return {};
        const unsigned set = setIndex(load), base = set * ways;
        auto *e = const_cast<Entry *>(find(load, store));
        Update result;
        if (!e) {
            // Independent cold loads do not allocate a prediction.
            if (!dependent) return result;
            unsigned victim = order[set].back();
            for (unsigned w = 0; w < ways; ++w)
                if (!entries[base + w].valid) { victim = w; break; }
            e = &entries[base + victim];
            result = {true, e->valid, e->valid && profile().predicts(e->counter),
                      e->valid && e->load == loadTag(load)};
            *e = {loadTag(load), pairs() ? store : 0, 0, true};
            auto &r = order[set];
            r.erase(std::find(r.begin(), r.end(), victim));
            r.insert(r.begin(), victim);
        }
        const bool before = profile().predicts(e->counter);
        e->counter = profile().update(e->counter, dependent);
        result.activated = !before && profile().predicts(e->counter);
        result.demoted = before && !profile().predicts(e->counter);
        return result;
    }
    void clear()
    {
        for (auto &e : entries) e = {};
        for (auto &set : order)
            for (unsigned w = 0; w < ways; ++w) set[w] = w;
    }
    /** MRU-to-victim ranks; exposed to verify Table I's finite fingerprint. */
    const std::vector<unsigned> &ranks(unsigned set) const { return order[set]; }
    void touch(unsigned set, unsigned way)
    {
        auto &r = order[set];
        const unsigned rank = std::find(r.begin(), r.end(), way) - r.begin();
        if (kind == Kind::Zen5) {
            // Minimal rank model matching Table I; general Zen5 RTL is unknown.
            static constexpr unsigned perm[4][4] = {
                {0, 1, 2, 3}, {1, 2, 3, 0}, {2, 0, 3, 1}, {3, 0, 1, 2}};
            auto old = r;
            for (unsigned i = 0; i < 4; ++i) r[i] = old[perm[rank][i]];
        } else {
            r.erase(r.begin() + rank);
            r.insert(r.begin(), way);
        }
    }

  private:
    Kind kind;
    int thresholdOverride;
    bool decayEnabled;
    unsigned indexShift;
    unsigned ways;
    std::vector<Entry> entries;
    std::vector<std::vector<unsigned>> order;
};

} } // namespace gem5::o3
#endif
