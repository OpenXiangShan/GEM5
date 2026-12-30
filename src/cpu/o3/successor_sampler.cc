#include "cpu/o3/successor_sampler.hh"

#include <algorithm>
#include <fstream>

#include "base/logging.hh"
#include "base/output.hh"
#include "cpu/base.hh"

namespace gem5::o3
{

SuccessorSampler::SuccessorSampler(const std::string &mode, unsigned size,
                                   Counter warmup, unsigned matches)
    : stride(mode == "perfect_stride"),
      changesOnly(mode == "context_change" || mode == "period_change"),
      periodic(mode == "period_pattern" || mode == "period_perfect" ||
               mode == "period_change"),
      pattern(mode == "period_pattern"), minMatches(matches),
      window(stride ? 2 : size), warmupUntil(warmup)
{
    fatal_if(periodic && (size < 2 || size > 128 || !matches),
             "Invalid period size or threshold");
    fatal_if(!periodic && !stride && size < 3, "Context requires at least three values");
}

std::unique_ptr<LoadSampler::Record>
SuccessorSampler::snapshot(Addr pc) const
{
    auto s = std::make_unique<Snapshot>();
    auto it = entries.find(pc);
    if (it != entries.end()) {
        s->commits = it->second.commits;
        s->base = it->second.run >= 512;
    }
    return s;
}

void
SuccessorSampler::bind(Addr pc, Record *record, RegVal actual)
{
    auto &s = static_cast<Snapshot &>(*record);
    s.distance = ++pending[pc];
    if (s.base) {
        s.issue = true;
        return;
    }
    if (warmupUntil || !s.commits || (!periodic && s.commits < window))
        return;

    const auto &e = entries.at(pc);
    const auto &h = e.history;
    RegVal b = h.back();
    if (periodic) {
        if (!e.period)
            return;
        // Distance includes this load. Read the last complete cycle.
        b = h[h.size() - e.period + (s.distance - 1) % e.period];
    } else if (stride) {
        const RegVal a = h[window - 2];
        if (a == b)
            return;
        b += (b - a) * s.distance;
    } else {
        RegVal a = h[window - 2];
        // Roll forward without using the values of outstanding loads.
        for (unsigned i = 0; i < s.distance; ++i) {
            auto it = e.successors.find({a, b});
            if (it == e.successors.end())
                return;
            a = b;
            b = it->second.second;
        }
    }
    s.valid = true;
    s.candidate = b;
    s.changed = b != h.back();
    s.issue = pattern || (b == actual && (!changesOnly || s.changed));
}

void
SuccessorSampler::release(Addr pc)
{
    auto &count = pending.at(pc);
    fatal_if(!count, "Unbalanced Oracle load at %#lx", pc);
    --count;
}

bool
SuccessorSampler::selected(const Record *record) const
{
    return record && static_cast<const Snapshot *>(record)->issue;
}

void
SuccessorSampler::commit(Addr pc, RegVal value, const Record *record)
{
    auto &e = entries[pc];
    const auto &s = static_cast<const Snapshot &>(*record);
    fatal_if(e.commits + 1 - s.commits != s.distance,
             "Oracle load distance mismatch at %#lx", pc);
    if (s.base) {
        ++e.base;
    } else if (s.valid) {
        auto &c = s.changed ? e.changed : e.same;
        ++c.trials;
        c.hits += s.candidate == value;
        c.issued += s.issue;
        fatal_if(s.issue != (pattern || (s.candidate == value &&
                                      (!changesOnly || s.changed))),
                 "Oracle candidate mismatch at %#lx", pc);
    }

    auto &h = e.history;
    e.run = !h.empty() && h.back() == value ? std::min(512u, e.run + 1) : 1;
    if (periodic) {
        if (e.streak.empty())
            e.streak.resize(window + 1);
        e.period = 0;
        // Compare before insertion. All phases share one streak per lag.
        // Ascending scan keeps the shortest lag on a tie.
        for (unsigned n = 2; n <= h.size(); ++n) {
            auto &run = e.streak[n];
            run = h[h.size() - n] == value ? run + 1 : 0;
            if (run >= n && run >= minMatches && run > e.streak[e.period])
                e.period = n;
        }
    }
    if (h.size() == window) {
        if (!stride && !periodic) {
            auto it = e.successors.find({h[0], h[1]});
            if (it->second.first == e.commits - window + 3)
                e.successors.erase(it);
        }
        h.pop_front();
    }
    ++e.commits;
    if (!stride && !periodic && h.size() >= 2)
        e.successors[{h[h.size() - 2], h.back()}] = {e.commits, value};
    h.push_back(value);
}

void
SuccessorSampler::reset()
{
    if (warmupUntil && BaseCPU::numSimulatedInsts() >= warmupUntil)
        warmupUntil = 0;
    for (auto &item : entries) {
        item.second.base = 0;
        item.second.same = item.second.changed = {};
    }
}

void
SuccessorSampler::dump() const
{
    const auto path = simout.resolve("oracle_lvp_successor.csv");
    std::ofstream out(path);
    out << "pc,kind,trials,hits,issued\n";
    for (const auto &[pc, e] : entries) {
        auto write = [&out, addr = pc](const char *kind, Counts c) {
            if (c.trials)
                out << "0x" << std::hex << addr << std::dec << ',' << kind
                    << ',' << c.trials << ',' << c.hits << ',' << c.issued << '\n';
        };
        write("base", {e.base, e.base, e.base});
        write("same", e.same);
        write("change", e.changed);
    }
    out.close();
    fatal_if(!out, "Failed to write %s", path);
}

} // namespace gem5::o3
