#include "cpu/o3/load_pattern_sampler.hh"

#include <algorithm>
#include <array>
#include <deque>
#include <fstream>
#include <iomanip>
#include <set>
#include <vector>

#include "base/logging.hh"
#include "base/output.hh"

namespace gem5::o3
{
namespace
{

enum Pattern { Constant, Stride, Periodic, Dominant, Context, Top4, Count };
constexpr const char *Names[] = {
    "constant", "stride", "periodic", "dominant", "context", "top4"
};
constexpr unsigned MaxPeriod = 8;

struct Snapshot : valuepred::VPPredictionRecord
{
    std::array<double, Count> match{};
    std::array<RegVal, Count> candidate{};
    bool hasContext = false;
    std::array<RegVal, 4> top{};
    unsigned numTop = 0;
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

    // Each predecessor owns its successors in chronological order.
    std::unordered_map<RegVal, std::deque<RegVal>> successors;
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
            auto &s = successors.at(h.front());
            if (s.size() > 1)
                contextHits -= s[0] == s[1];
            s.pop_front();
            if (s.empty())
                successors.erase(h.front());
            updateFrequency(h.front(), -1);
            h.pop_front();
        }
        const auto n = h.size();
        for (unsigned i = 1; i <= MaxPeriod && i <= n; ++i)
            equal[i] += h[n - i] == v;
        if (n >= 2)
            strides += sameStride(h[n - 2], h.back(), v);
        if (n) {
            auto &s = successors[h.back()];
            if (!s.empty())
                contextHits += s.back() == v;
            s.push_back(v);
        }
        updateFrequency(v, 1);
        h.push_back(v);
    }
};

LoadPatternSampler::LoadPatternSampler(unsigned size) : window(size)
{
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
    for (; best != e.ranked.rend() && r->numTop < r->top.size(); ++best) {
        r->top[r->numTop++] = best->second;
        r->match[Top4] += double(best->first) / window;
    }
    r->match[Context] = double(e.contextHits) / (window - 1);
    auto next = e.successors.find(h.back());
    if (next != e.successors.end()) {
        r->hasContext = true;
        r->candidate[Context] = next->second.back();
    }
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
        for (unsigned i = 0; i < Count; ++i) {
            t.match[i] += r.match[i];
            bool hit = r.candidate[i] == value;
            if (i == Stride)
                hit &= r.candidate[Stride] != r.candidate[Constant];
            if (i == Context)
                hit &= r.hasContext;
            if (i == Top4) {
                auto end = r.top.begin() + r.numTop;
                hit = std::find(r.top.begin(), end, value) != end;
            }
            t.hits[i] += hit;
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
            if (!t->samples)
                out << ",,";
            else
                out << ',' << 100 * t->match[i] / t->samples
                    << ',' << 100.0 * t->hits[i] / t->samples;
        }
        out << '\n';
    }
    out.close();
    fatal_if(!out, "Failed to write %s", path);
}

} // namespace gem5::o3
