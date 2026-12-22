#ifndef PREFETCH_AGENT_GATE_HH
#define PREFETCH_AGENT_GATE_HH

#include <array>
#include <cstdint>

#include "registry.hh"

namespace prefetch_agent
{
// Counters are hardware state; feedback comes from real cache issue/use events.
class Gate
{
    struct Feedback
    {
        uint16_t issued = 0;
        uint16_t useful = 0;
        uint16_t unused = 0;
        uint16_t probes = 0;
    };
    Engines engines;
    std::array<Feedback, 4> feedback{};
    unsigned turn = 0;

  public:
    static int slot(unsigned source, unsigned first)
    {
        return source >= first && source < first + 4 ? source - first : -1;
    }
    void issued(unsigned i)
    {
        auto &f = feedback[i];
        if (f.issued == 255) {
            f.issued >>= 1;
            f.useful >>= 1;
            f.unused >>= 1;
        }
        ++f.issued;
    }
    void useful(unsigned i)
    {
        auto &f = feedback[i];
        if (f.useful < 255)
            ++f.useful;
    }
    void unused(unsigned i)
    {
        auto &f = feedback[i];
        if (f.unused < 255)
            ++f.unused;
    }
    // One prediction output port shared across active engines. Each engine has
    // its own one-read/one-write training port; caller admits one demand/cycle.
    bool access(unsigned mask, const Access &a, Prediction &out, unsigned &slot)
    {
        std::array<Prediction, 4> candidates{};
        std::array<bool, 4> valid{};
        for (unsigned i = 0; i < 4; ++i) {
            if (!(mask & (1U << i)))
                continue;
            valid[i] = engines.access(i, a, &candidates[i], 1) != 0;
        }
        for (unsigned j = 0; j < 4; ++j) {
            const unsigned i = (turn + j) % 4;
            if (!valid[i])
                continue;
            auto &f = feedback[i];
            // Low-usefulness engines retain a 1/32 probe rate for recovery.
            if (f.issued >= 32 &&
                (f.useful * 4 < f.issued || f.unused > f.useful * 3) &&
                (++f.probes & 31))
                continue;
            out = candidates[i];
            slot = i;
            turn = (i + 1) % 4;
            return true;
        }
        return false;
    }
};
}
#endif
