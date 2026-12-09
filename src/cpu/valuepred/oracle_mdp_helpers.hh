#ifndef __CPU_VALUEPRED_ORACLE_MDP_HELPERS_HH__
#define __CPU_VALUEPRED_ORACLE_MDP_HELPERS_HH__

#include <cstdint>

namespace gem5::valuepred
{

inline bool
oracleOverlap(uint64_t a, unsigned an, uint64_t b, unsigned bn)
{
    return an && bn && (a <= b ? b - a < an : a - b < bn);
}

inline bool
oracleCovers(uint64_t store, unsigned sn, uint64_t load, unsigned ln)
{
    return ln && store <= load && load - store <= sn &&
        ln <= sn - (load - store);
}

inline uint64_t
oracleLoadValue(uint64_t data, unsigned bytes, bool unsignedLoad, bool fp)
{
    if (bytes == 8)
        return data;
    const unsigned bits = bytes * 8;
    const uint64_t mask = (uint64_t(1) << bits) - 1;
    data &= mask;
    if (fp || (!unsignedLoad && (data & (uint64_t(1) << (bits - 1)))))
        data |= ~mask;
    return data;
}

} // namespace gem5::valuepred
#endif
