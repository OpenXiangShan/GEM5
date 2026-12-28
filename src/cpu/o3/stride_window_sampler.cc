#include "cpu/o3/stride_window_sampler.hh"

#include <algorithm>
#include <fstream>
#include <iomanip>

#include "base/logging.hh"
#include "base/output.hh"
#include "cpu/base.hh"

namespace gem5::o3
{

StrideWindowSampler::StrideWindowSampler(
    unsigned size, Counter warmup, const std::vector<Addr> &pcs,
    const std::vector<unsigned> &windows)
    : defaultWindow(size), warmupUntil(warmup)
{
    auto valid = [](unsigned w) {
        return std::find(Windows.begin(), Windows.end(), w) != Windows.end();
    };
    fatal_if((size && (!valid(size) || !pcs.empty())) ||
             pcs.size() != windows.size(), "Invalid stride window or PC map");
    for (size_t i = 0; i < pcs.size(); ++i) {
        fatal_if(!valid(windows[i]), "Invalid stride window %u", windows[i]);
        const auto result = entries.try_emplace(pcs[i], windows[i]);
        fatal_if(!result.second, "Duplicate stride PC %#lx", pcs[i]);
    }
}

std::unique_ptr<LoadSampler::Record>
StrideWindowSampler::snapshot(Addr pc) const
{
    const auto it = entries.find(pc);
    if (it == entries.end())
        return nullptr;
    const auto &e = it->second;
    if (e.delta == 0 ? e.run < Constant :
                       (warmupUntil || e.run < Windows.front()))
        return nullptr;
    auto s = std::make_unique<Snapshot>();
    s->last = e.last;
    s->delta = e.delta;
    s->commits = e.commits;
    s->run = e.run;
    s->window = e.window;
    return s;
}

bool
StrideWindowSampler::selected(const Record *record) const
{
    const auto *s = static_cast<const Snapshot *>(record);
    return s && (!s->delta || (s->window && s->run >= s->window));
}

void
StrideWindowSampler::commit(Addr pc, RegVal value, const Record *record)
{
    auto &e = entries.try_emplace(pc, defaultWindow).first->second;
    const RegVal delta = value - e.last;
    if (!e.commits)
        e.run = 1;
    else if (delta != e.delta)
        e.run = 2;
    else
        e.run = std::min(e.run + 1, Windows.back());
    e.delta = delta;
    e.last = value;
    ++e.commits;
    if (!record)
        return;

    // Commit distance counts older same-PC instances still outstanding at
    // Rename, excluding squashes. Only diagnostics may use this information.
    const auto &s = static_cast<const Snapshot &>(*record);
    const uint64_t distance = e.commits - s.commits;
    const bool wrong = s.last + distance * s.delta != value;
    const bool one_step_wrong = s.last + s.delta != value;
    auto count = [&](Counts &c, unsigned size) {
        ++c.trials;
        c.inFlight += distance > 1;
        c.oneStepWrong += one_step_wrong;
        c.wrong += wrong;
        c.broken += e.run < size || (e.delta == 0) != (s.delta == 0);
    };
    if (!s.delta) {
        count(e.base, Constant);
    } else {
        for (size_t i = 0; i < Windows.size() && Windows[i] <= s.run; ++i)
            count(e.stride[i], Windows[i]);
    }
}

void
StrideWindowSampler::reset()
{
    if (warmupUntil && BaseCPU::numSimulatedInsts() >= warmupUntil)
        warmupUntil = 0;
    for (auto &[pc, e] : entries) {
        e.base = {};
        e.stride = {};
    }
}

void
StrideWindowSampler::dump() const
{
    const auto path = simout.resolve("oracle_lvp_stride.csv");
    std::ofstream out(path);
    out << "pc,pattern,window,selected,trials,in_flight,one_step_wrong,wrong,broken\n";
    for (const auto &[pc, e] : entries) {
        auto write = [&out, addr = pc, window = e.window](const Counts &c, unsigned size, bool base) {
            if (!c.trials)
                return;
            out << "0x" << std::hex << addr << std::dec
                << (base ? ",constant," : ",stride,") << size << ','
                << (base || size == window) << ',' << c.trials << ','
                << c.inFlight << ',' << c.oneStepWrong << ',' << c.wrong
                << ',' << c.broken << '\n';
        };
        write(e.base, Constant, true);
        for (size_t i = 0; i < Windows.size(); ++i)
            write(e.stride[i], Windows[i], false);
    }
    out.close();
    fatal_if(!out, "Failed to write %s", path);
}

} // namespace gem5::o3
