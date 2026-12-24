#include "cpu/o3/load_pattern_sampler.hh"

#include <algorithm>
#include <array>
#include <deque>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <vector>

#include "base/logging.hh"
#include "base/output.hh"

namespace gem5::o3
{
namespace
{

enum Pattern
{
    Constant, Stride, Periodic, Dominant, Context, LowCardinality, Unknown, Count
};
constexpr const char *Names[] = {
    "constant", "stride", "periodic", "dominant", "context",
    "low_cardinality", "unknown"
};
constexpr unsigned MaxPeriod = 8;

struct Snapshot : valuepred::VPPredictionRecord
{
    std::array<double, Count> match{};
    std::array<RegVal, Count> candidate{};
    bool hasContext = false;
    std::array<RegVal, 4> distinct{};
    unsigned numDistinct = 0;
};

struct Totals
{
    uint64_t commits = 0;
    uint64_t samples = 0;
    std::array<double, Count> match{};
    std::array<uint64_t, Count> hits{};
};

bool
sameStride(RegVal a, RegVal b, RegVal c)
{
    return a != b && b - a == c - b;
}

} // anonymous namespace

struct LoadPatternSampler::Entry
{
    Totals totals;
    std::deque<RegVal> values;
    std::array<unsigned, MaxPeriod + 1> equal{};
    unsigned strides = 0;
    unsigned contextHits = 0;

    // Keep successors of each two-value context in chronological order.
    using Key = std::pair<RegVal, RegVal>;
    std::map<Key, std::deque<RegVal>> successors;
    std::unordered_map<RegVal, unsigned> frequency;
    std::set<std::pair<unsigned, RegVal>> ranked;

    void
    updateFrequency(RegVal v, int delta)
    {
        auto &n = frequency[v];
        if (n)
            ranked.erase({n, v});
        n += delta;
        if (n)
            ranked.emplace(n, v);
        else
            frequency.erase(v);
    }

    void
    append(RegVal v, unsigned window)
    {
        auto &h = values;
        if (h.size() == window) {
            for (unsigned i = 1; i <= MaxPeriod && i < window; ++i)
                equal[i] -= h.front() == h[i];
            strides -= sameStride(h[0], h[1], h[2]);
            const Key oldest{h[0], h[1]};
            auto &s = successors.at(oldest);
            if (s.size() > 1)
                contextHits -= s[0] == s[1];
            s.pop_front();
            if (s.empty())
                successors.erase(oldest);
            updateFrequency(h.front(), -1);
            h.pop_front();
        }
        const auto n = h.size();
        for (unsigned i = 1; i <= MaxPeriod && i <= n; ++i)
            equal[i] += h[n - i] == v;
        if (n >= 2) {
            strides += sameStride(h[n - 2], h.back(), v);
            auto &s = successors[{h[n - 2], h.back()}];
            if (!s.empty())
                contextHits += s.back() == v;
            s.push_back(v);
        }
        updateFrequency(v, 1);
        h.push_back(v);
    }
};

LoadPatternSampler::LoadPatternSampler(unsigned size, double cutoff)
    : window(size), threshold(cutoff)
{
    fatal_if(!(threshold > 0 && threshold <= 1),
             "Unknown pattern threshold must be in (0, 1]");
    fatal_if(window < 4, "Load sampling requires at least four values");
}

LoadPatternSampler::~LoadPatternSampler() = default;

std::unique_ptr<LoadPatternSampler::Record>
LoadPatternSampler::snapshot(Addr pc) const
{
    auto it = entries.find(pc);
    if (it == entries.end() || it->second->values.size() < window)
        return nullptr;

    const auto &e = *it->second;
    const auto &h = e.values;
    auto r = std::make_unique<Snapshot>();
    r->match[Constant] = double(e.equal[1]) / (window - 1);
    r->candidate[Constant] = h.back();
    r->match[Stride] = double(e.strides) / (window - 2);
    r->candidate[Stride] = h.back() + (h.back() - h[window - 2]);
    for (unsigned i = 2; i <= MaxPeriod && i <= window / 2; ++i) {
        double score = double(e.equal[i]) / (window - i);
        if (i == 2 || score > r->match[Periodic]) {
            r->match[Periodic] = score;
            r->candidate[Periodic] = h[window - i];
        }
    }
    auto best = e.ranked.rbegin();
    r->match[Dominant] = double(best->first) / window;
    r->candidate[Dominant] = best->second;
    if (e.frequency.size() <= r->distinct.size()) {
        r->match[LowCardinality] = 1;
        for (const auto &item : e.frequency)
            r->distinct[r->numDistinct++] = item.first;
    }
    r->match[Context] = double(e.contextHits) / (window - 2);
    auto next = e.successors.find({h[window - 2], h.back()});
    if (next != e.successors.end()) {
        r->hasContext = true;
        r->candidate[Context] = next->second.back();
    }
    // Classify with Rename-visible history only, before inspecting the value.
    r->match[Unknown] = *std::max_element(r->match.begin(),
                                          r->match.begin() + Unknown) < threshold;
    return r;
}

void
LoadPatternSampler::commit(Addr pc, RegVal value, const Record *record)
{
    auto &e = entries[pc];
    if (!e)
        e = std::make_unique<Entry>();
    auto &t = e->totals;
    ++t.commits;
    if (record) {
        const auto &r = static_cast<const Snapshot &>(*record);
        ++t.samples;
        bool anyHit = false;
        for (unsigned i = 0; i < Unknown; ++i) {
            t.match[i] += r.match[i];
            bool hit = r.candidate[i] == value;
            if (i == Stride)
                hit &= r.candidate[Stride] != r.candidate[Constant];
            if (i == Context)
                hit &= r.hasContext;
            if (i == LowCardinality) {
                auto end = r.distinct.begin() + r.numDistinct;
                hit = std::find(r.distinct.begin(), end, value) != end;
            }
            t.hits[i] += hit;
            anyHit |= hit;
        }
        if (r.match[Unknown]) {
            ++t.match[Unknown];
            t.hits[Unknown] += !anyHit;
        }
    }
    e->append(value, window);
}

void
LoadPatternSampler::reset()
{
    // Preserve warmup history and in-flight snapshots across stats resets.
    for (auto &[pc, entry] : entries)
        entry->totals = {};
}

void
LoadPatternSampler::dump() const
{
    std::vector<std::pair<Addr, const Totals *>> rows;
    for (const auto &[pc, entry] : entries) {
        if (entry->totals.commits)
            rows.emplace_back(pc, &entry->totals);
    }
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
        if (a.second->commits != b.second->commits)
            return a.second->commits > b.second->commits;
        return a.first < b.first;
    });
    const auto path = simout.resolve("oracle_lvp_sample.csv");
    std::ofstream out(path);
    out << "pc,commits,samples";
    for (auto name : Names)
        out << ',' << name << "_match_pct," << name << "_next_pct";
    out << '\n' << std::fixed << std::setprecision(6);
    for (auto [pc, t] : rows) {
        out << "0x" << std::hex << pc << std::dec << ',' << t->commits
            << ',' << t->samples;
        for (unsigned i = 0; i < Count; ++i) {
            out << ',';
            if (t->samples)
                out << 100 * t->match[i] / t->samples;
            // Binary classes only have a next-value test when selected.
            const double trials = i >= LowCardinality ? t->match[i] : t->samples;
            out << ',';
            if (trials)
                out << 100.0 * t->hits[i] / trials;
        }
        out << '\n';
    }
    out.close();
    fatal_if(!out, "Failed to write %s", path);
}

} // namespace gem5::o3
