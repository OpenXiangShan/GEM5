#ifndef __SIM_LBM_LINE_TRACE_HH__
#define __SIM_LBM_LINE_TRACE_HH__

#include <cstdio>
#include <cstdlib>

#include "mem/packet.hh"
#include "sim/cur_tick.hh"

namespace gem5::lbmtrace
{
inline const bool requested = std::getenv("GEM5_LBM_LINE_TRACE") != nullptr;
inline bool active = false;

inline void event(const char *kind, PacketPtr pkt, unsigned block_size,
                  Tick ready = 0, unsigned mask = 0, Addr pc = 0)
{
    if (!active || !pkt)
        return;
    std::fprintf(stderr, "LBM,%llu,%s,%p,%llx,%llu,%u,%llx\n",
                 static_cast<unsigned long long>(curTick()), kind,
                 static_cast<void *>(pkt),
                 static_cast<unsigned long long>(pkt->getBlockAddr(block_size)),
                 static_cast<unsigned long long>(ready), mask,
                 static_cast<unsigned long long>(pc));
}
} // namespace gem5::lbmtrace

#endif
