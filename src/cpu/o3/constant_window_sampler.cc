#include "cpu/o3/constant_window_sampler.hh"

#include <algorithm>
#include <fstream>
#include <iomanip>

#include "base/logging.hh"
#include "base/output.hh"
#include "cpu/base.hh"

namespace gem5::o3
{

ConstantWindowSampler::ConstantWindowSampler(
    unsigned fallback, const std::vector<Addr> &pcs,
    const std::vector<unsigned> &windows, Counter warmup)
    : defaultWindow(fallback), warmupUntil(warmup)
{
    auto valid = [](unsigned w) {
        return std::find(Windows.begin(), Windows.end(), w) != Windows.end();
    };
    fatal_if(!valid(fallback) || pcs.size() != windows.size() ||
             ((!pcs.empty() || warmup) && fallback != Windows.back()),
             "Invalid selective constant default window or PC map");
    for (size_t i = 0; i < pcs.size(); ++i) {
        fatal_if(!valid(windows[i]), "Invalid constant window %u", windows[i]);
        const auto result = entries.try_emplace(pcs[i], windows[i]);
        fatal_if(!result.second, "Duplicate constant PC %#lx", pcs[i]);
    }
}

std::unique_ptr<LoadSampler::Record>
ConstantWindowSampler::snapshot(Addr pc) const
{
    const auto it = entries.find(pc);
    // A Rename before the ROI must keep its W512 decision even if the
    // instruction commits after the reset. Do not count it as an extra trial.
    const unsigned minimum = warmupUntil ? Windows.back() : Windows.front();
    if (it == entries.end() || it->second.run < minimum)
        return nullptr;
    const auto &e = it->second;
    auto record = std::make_unique<Snapshot>();
    record->last = e.last;
    record->run = e.run;
    record->window = e.window;
    return record;
}

bool
ConstantWindowSampler::selected(const Record *record) const
{
    const auto *s = static_cast<const Snapshot *>(record);
    return s && s->run >= s->window;
}

void
ConstantWindowSampler::commit(Addr pc, RegVal value, const Record *record)
{
    auto &e = entries.try_emplace(pc, defaultWindow).first->second;
    e.run = value == e.last ? std::min(e.run + 1, Windows.back()) : 1;
    e.last = value;
    if (!record)
        return;

    // Count the W512 base once. Smaller windows count only opportunities
    // added to that base, so safe hot loads cannot dilute the incremental risk.
    const auto &s = static_cast<const Snapshot &>(*record);
    const size_t first = s.run == Windows.back() ? Windows.size() - 1 : 0;
    for (size_t i = first; i < Windows.size() && Windows[i] <= s.run; ++i) {
        auto &counts = e.counts[i];
        ++counts.trials;
        counts.wrong += s.last != value;
        counts.broken += e.run < Windows[i];
    }
}

void
ConstantWindowSampler::reset()
{
    // Single-hart only. Initialization resets must not enable the map early.
    if (warmupUntil && BaseCPU::numSimulatedInsts() >= warmupUntil)
        warmupUntil = 0;
    // Keep warmup state and already captured Rename snapshots.
    for (auto &[pc, entry] : entries)
        entry.counts = {};
}

void
ConstantWindowSampler::dump() const
{
    const auto path = simout.resolve("oracle_lvp_windows.csv");
    std::ofstream out(path);
    out << "pc,window,selected,trials,wrong,broken\n";
    for (const auto &[pc, entry] : entries) {
        for (size_t i = 0; i < Windows.size(); ++i) {
            const auto &c = entry.counts[i];
            if (c.trials) {
                const bool active = Windows[i] == Windows.back() ||
                                    Windows[i] == entry.window;
                out << "0x" << std::hex << pc << std::dec << ',' << Windows[i]
                    << ',' << active << ',' << c.trials << ',' << c.wrong
                    << ',' << c.broken << '\n';
            }
        }
    }
    out.close();
    fatal_if(!out, "Failed to write %s", path);
}

} // namespace gem5::o3
