#ifndef PREFETCH_AGENT_SUBPREFETCHER_HH
#define PREFETCH_AGENT_SUBPREFETCHER_HH
#include <cstddef>
#include <cstdint>

namespace prefetch_agent
{
// Only causal observations. Addresses and outputs are 64-byte line numbers.
struct Access
{
    uint64_t cycle;
    uint64_t pc;
    uint64_t line;
    bool miss;
    bool late;
};
struct Prediction
{
    uint64_t line;
};
// A candidate defines namespace candidate { struct Predictor { ... }; }.
// unsigned access(const Access&, Prediction*, unsigned capacity);
// All persistent state is stored inside Predictor. No static mutable state,
// allocation, pointers, IO, data values, PC/address literals or external deps.
// sizeof(Predictor) is charged as an upper bound on hardware state, including
// tags, counters, valid bits and C++ padding; ports/latency are separate costs.
}
#endif
