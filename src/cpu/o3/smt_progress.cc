#include "cpu/o3/smt_progress.hh"

#include <algorithm>
#include <cassert>
#include <ostream>

namespace gem5
{
namespace o3
{

SmtProgressSampler::SmtProgressSampler(unsigned interval, std::ostream &output)
    : interval(interval), out(output)
{
    assert(interval > 0);
    out << "epoch,window_id,start_cycle,end_cycle,window_cycles,"
           "committed_t0,committed_t1,cumulative_t0,cumulative_t1,"
           "active_cycles_t0,active_cycles_t1,both_active_cycles,"
           "no_progress_t0,no_progress_t1,partial_window\n";
}

void
SmtProgressSampler::tick(Counts committed, std::array<bool, 2> active)
{
    for (unsigned i = 0; i < 2; ++i) {
        assert(committed[i] >= cumulative[i]);
        window.committed[i] += committed[i] - cumulative[i];
        window.active[i] += active[i];
        window.noProgress[i] += active[i] && committed[i] == cumulative[i];
    }
    window.bothActive += active[0] && active[1];
    cumulative = committed;
    advance(1);
}

void
SmtProgressSampler::idle(uint64_t cycles)
{
    while (cycles) {
        const auto step = std::min(cycles, interval - window.cycles);
        advance(step);
        cycles -= step;
    }
}

void
SmtProgressSampler::advance(uint64_t cycles)
{
    window.cycles += cycles;
    if (window.cycles == interval) {
        writeWindow();
        ++windowId;
        start += interval;
        window = {};
    }
}

void
SmtProgressSampler::writeWindow()
{
    out << epoch << ',' << windowId << ',' << start << ','
        << start + window.cycles << ',' << window.cycles << ','
        << window.committed[0] << ',' << window.committed[1] << ','
        << cumulative[0] << ',' << cumulative[1] << ','
        << window.active[0] << ',' << window.active[1] << ','
        << window.bothActive << ',' << window.noProgress[0] << ','
        << window.noProgress[1] << ',' << (window.cycles < interval) << '\n';
}

void
SmtProgressSampler::dump()
{
    if (window.cycles) {
        // A dump is a snapshot, not a boundary. Replace this provisional
        // row on the next write: all counters grow and the flag is one digit.
        const auto pos = out.tellp();
        writeWindow();
        out.seekp(pos);
    }
    out.flush();
}

void
SmtProgressSampler::reset()
{
    if (window.cycles) {
        writeWindow();
    }
    ++epoch;
    start = windowId = 0;
    cumulative = {};
    window = {};
}

} // namespace o3
} // namespace gem5
