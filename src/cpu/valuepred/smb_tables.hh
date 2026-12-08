/* Copyright (c) 2026. All rights reserved. */
#ifndef __CPU_VALUEPRED_SMB_TABLES_HH__
#define __CPU_VALUEPRED_SMB_TABLES_HH__

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace gem5::valuepred
{

// HPCA 2025 MASCOT, Sections IV-B--E. Store Sets still owns MDP.
class SmbTables
{
  public:
    static constexpr unsigned Banks = 8;
    static constexpr unsigned Ways = 4;
    static constexpr std::array<unsigned, Banks> Histories =
        {0, 2, 4, 8, 16, 32, 64, 128};

    struct Key
    {
        uint16_t set = 0;
        uint16_t tag = 0;
    };

    struct Prediction
    {
        std::array<Key, Banks> keys{};
        int bank = -1;
        unsigned way = 0;
        unsigned distance = 0;
        unsigned confidence = 0;
        unsigned bypass = 0;
        bool highConfidence = false;

        bool canBypass() const
        { return active && distance && highConfidence; }
        bool active = false;
    };

    struct Update
    {
        int allocatedBank = -1;
        bool replacement = false;
        bool aged = false;
    };

    explicit SmbTables(bool enabled = false, unsigned bypassBits = 2)
        : enabled(enabled), bypassBits(bypassBits), maxBypass((1u << bypassBits) - 1)
    {
        entries.fill(512);
        tagBits.fill(16);
        if (enabled) {
            for (unsigned b = 0; b < Banks; ++b)
                tables[b].resize(entries[b] / Ways);
        }
    }

    // The caller folds branch directions and five-bit indirect targets.
    Prediction
    predict(uint64_t pc, const std::array<uint64_t, Banks> &history) const
    {
        Prediction p;
        if (!enabled)
            return p;
        p.active = true;
        for (unsigned b = 0; b < Banks; ++b) {
            const uint64_t h = b == 0 ? 0 : history[b];
            auto &key = p.keys[b];
            key.set = fold((pc >> 1) ^ h, indexBits(b));
            key.tag = fold((pc >> 1) ^ (h >> 1) ^ (h << 7), tagBits[b]);
            const auto &set = tables[b][key.set];
            for (unsigned w = 0; w < Ways; ++w) {
                const auto &e = set[w];
                if (e.valid && e.tag == key.tag) {
                    p.bank = b;
                    p.way = w;
                    p.distance = e.distance;
                    p.confidence = e.useful;
                    p.bypass = e.bypass;
                    break;
                }
            }
        }
        p.highConfidence = p.confidence == 7 && p.bypass == maxBypass;
        return p;
    }

    Update
    train(const Prediction &p, unsigned actual, bool bypassable)
    {
        Update result;
        if (!enabled || !p.active || actual > 127)
            return result;
        const bool correct = p.distance == actual;
        if (p.bank >= 0) {
            auto &e = tables[p.bank][p.keys[p.bank].set][p.way];
            // A delayed update must not modify a replacement entry.
            if (e.valid && e.tag == p.keys[p.bank].tag &&
                e.distance == p.distance) {
                if (correct)
                    e.useful = std::min(7u, e.useful + 1);
                else if (e.useful)
                    --e.useful;
                e.bypass = correct && bypassable ?
                    std::min(maxBypass, e.bypass + 1) : 0;
            }
        }
        if (correct)
            return result;

        int firstBlocked = -1;
        unsigned failures = 0;
        for (unsigned b = p.bank + 1; b < Banks; ++b) {
            auto &set = tables[b][p.keys[b].set];
            // Another in-flight instance may already have allocated this key.
            auto matching = std::find_if(set.begin(), set.end(),
                [&](const Entry &e) {
                    return e.valid && e.tag == p.keys[b].tag;
                });
            if (matching != set.end()) {
                if (matching->distance == actual)
                    return result;
                continue;
            }
            auto victim = std::find_if(set.begin(), set.end(),
                [](const Entry &e) { return !e.valid; });
            if (victim == set.end()) {
                victim = std::find_if(set.begin(), set.end(),
                    [](const Entry &e) { return e.useful == 0; });
            }
            if (victim != set.end()) {
                result.replacement = victim->valid;
                *victim = Entry{p.keys[b].tag, actual, actual ? 6u : 2u,
                                bypassable ? 1u : 0u, true};
                result.allocatedBank = b;
                break;
            }
            if (firstBlocked < 0)
                firstBlocked = b;
            ++failures;
        }
        // Section IV-C: after the first and second allocation attempts fail,
        // age only the first blocked set, even if a later table succeeds.
        if (failures >= 2) {
            for (auto &e : tables[firstBlocked][p.keys[firstBlocked].set]) {
                if (e.useful)
                    --e.useful;
            }
            result.aged = true;
        }
        return result;
    }

    unsigned
    tableBits() const
    {
        unsigned bits = 0;
        if (enabled) {
            for (unsigned b = 0; b < Banks; ++b)
                bits += entries[b] * (tagBits[b] + 7 + 3 + bypassBits + 1);
        }
        return bits;
    }

  private:
    struct Entry
    {
        unsigned tag = 0;
        unsigned distance = 0;
        unsigned useful = 0;
        unsigned bypass = 0;
        bool valid = false;
    };
    bool enabled;
    const unsigned bypassBits;
    const unsigned maxBypass;
    std::array<unsigned, Banks> entries;
    std::array<unsigned, Banks> tagBits;
    std::array<std::vector<std::array<Entry, Ways>>, Banks> tables;

    unsigned
    indexBits(unsigned b) const
    {
        unsigned bits = 0;
        for (unsigned n = entries[b] / Ways; n > 1; n >>= 1)
            ++bits;
        return bits;
    }

    static uint16_t
    fold(uint64_t value, unsigned bits)
    {
        const uint64_t mask = (1ULL << bits) - 1;
        uint64_t result = 0;
        while (value) {
            result ^= value & mask;
            value >>= bits;
        }
        return result;
    }
};

} // namespace gem5::valuepred
#endif
