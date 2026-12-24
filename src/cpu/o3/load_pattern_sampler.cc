#include "cpu/o3/load_pattern_sampler.hh"

#include <algorithm>
#include <array>
#include <deque>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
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

struct Snapshot : OracleRecord
{
    std::array<double, Count> match{};
    unsigned mask = 0;
};

struct Totals
{
    uint64_t commits = 0;
    uint64_t samples = 0;
    std::array<double, Count> match{};
    std::array<uint64_t, Count> trials{};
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
    Snapshot current;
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

LoadPatternSampler::LoadPatternSampler(unsigned size, double cutoff,
                                       const std::string &classes)
    : window(size), threshold(cutoff)
{
    fatal_if(!(threshold > 0 && threshold <= 1),
             "Pattern threshold must be in (0, 1]");
    std::istringstream list(classes);
    std::string name;
    while (std::getline(list, name, ',')) {
        auto it = std::find(std::begin(Names), std::end(Names), name);
        fatal_if(it == std::end(Names), "Invalid Oracle LVP class '%s'", name);
        enabled |= 1u << (it - std::begin(Names));
    }
    fatal_if(!classes.empty() && classes.back() == ',', "Empty Oracle LVP class");
    fatal_if(window < 4, "Load sampling requires at least four values");
}

LoadPatternSampler::~LoadPatternSampler() = default;

std::unique_ptr<LoadPatternSampler::Record>
LoadPatternSampler::snapshot(Addr pc) const
{
    auto it = entries.find(pc);
    if (it == entries.end() || it->second->values.size() < window)
        return nullptr;

    return std::make_unique<Snapshot>(it->second->current);
}

bool
LoadPatternSampler::selected(const Record *record) const
{
    return record && (static_cast<const Snapshot *>(record)->mask & enabled);
}

void
LoadPatternSampler::commit(Addr pc, RegVal value, const Record *record)
{
    auto &entry = entries[pc];
    if (!entry)
        entry = std::make_unique<Entry>();
    auto &e = *entry;
    auto &t = e.totals;
    ++t.commits;
    e.append(value, window);
    if (e.values.size() < window)
        return;

    // Recompute membership once per committed load. All intervening Renames
    // see this same committed history, including after a squash.
    auto &now = e.current;
    auto &score = now.match;
    score[Constant] = double(e.equal[1]) / (window - 1);
    score[Stride] = double(e.strides) / (window - 2);
    score[Periodic] = 0;
    for (unsigned i = 2; i <= MaxPeriod && i <= window / 2; ++i)
        score[Periodic] = std::max(score[Periodic], double(e.equal[i]) / (window - i));
    score[Dominant] = double(e.ranked.rbegin()->first) / window;
    score[Context] = double(e.contextHits) / (window - 2);
    score[LowCardinality] = e.frequency.size() <= 4;
    now.mask = 0;
    for (unsigned i = 0; i < Unknown; ++i) {
        if (score[i] >= threshold)
            now.mask |= 1u << i;
    }
    score[Unknown] = now.mask == 0;
    if (!now.mask)
        now.mask = 1u << Unknown;

    if (!record)
        return;
    const auto &before = static_cast<const Snapshot &>(*record);
    ++t.samples;
    for (unsigned i = 0; i < Count; ++i) {
        t.match[i] += before.match[i];
        if (before.mask & (1u << i)) {
            ++t.trials[i];
            t.hits[i] += (now.mask >> i) & 1u;
        }
    }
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
            const auto trials = t->trials[i];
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
