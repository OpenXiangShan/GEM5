// Standalone DRAMsim3 differential workload. Run each library in a fresh cwd.
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>

#include "dramsim3.h"

int
main(int argc, char **argv)
{
    if (argc != 4) {
        std::cerr << "usage: host_speed_test config cycles period (0=idle)\n";
        return 2;
    }
    const auto cycles = std::stoull(argv[2]);
    const auto period = std::stoull(argv[3]);
    uint64_t cycle = 0, sent = 0, done = 0, hash = 0;
    auto mix = [&](uint64_t value) {
        hash = (hash ^ value) * 1099511628211ULL;
    };
    auto complete = [&](uint64_t addr, bool write) {
        mix(cycle);
        mix(addr | write);
        ++done;
    };
    auto *mem = dramsim3::GetMemorySystem(
        argv[1], ".", [&](uint64_t addr) { complete(addr, false); },
        [&](uint64_t addr) { complete(addr, true); });
    uint64_t state = 1;
    for (; cycle < cycles; ++cycle) {
        if (cycle == cycles / 3)
            mem->ResetStats();
        if (period && cycle % period == 0) {
            // Bursts at one address also exercise merged reads and writes.
            if (sent % 5 == 0)
                state = state * 6364136223846793005ULL + 1;
            const uint64_t addr = (state >> 36) << 6;
            const bool write = sent % 7 < 2;
            if (mem->WillAcceptTransaction(addr, write)) {
                if (!mem->AddTransaction(addr, write))
                    return 1;
                mix(cycle);
                ++sent;
            }
        }
        mem->ClockTick();
    }
    mem->PrintStats();
    std::cout << sent << ' ' << done << ' ' << hash << '\n';
    delete mem;
}
