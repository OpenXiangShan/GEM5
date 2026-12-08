#ifndef __CPU_VALUEPRED_SMB_VALUE_HH__
#define __CPU_VALUEPRED_SMB_VALUE_HH__

#include <cstdint>

namespace gem5::valuepred
{

// Only ordinary scalar loads use this path. Actual memory execution is retained.
inline uint64_t
smbValue(uint64_t data, unsigned bytes, bool unsignedLoad, bool floating)
{
    if (bytes == 8)
        return data;
    const uint64_t mask = (1ULL << (bytes * 8)) - 1;
    data &= mask;
    if (floating)
        return data | ~mask; // RISC-V NaN boxing for FLW.
    if (unsignedLoad)
        return data;
    const uint64_t sign = 1ULL << (bytes * 8 - 1);
    return (data ^ sign) - sign;
}

inline bool
smbAddressValid(uint64_t loadAddr, unsigned loadBytes,
                uint64_t storeAddr, unsigned storeBytes,
                bool normal, bool producerReady)
{
    return normal && producerReady && loadAddr == storeAddr &&
        loadBytes <= storeBytes && loadBytes && storeBytes <= 8 &&
        !(loadAddr & (loadBytes - 1)) &&
        (loadAddr & 4095) + loadBytes <= 4096 &&
        (storeAddr & 4095) + storeBytes <= 4096;
}

inline bool
smbNeedsRecovery(bool applied, bool noFault, bool addressValid,
                 uint64_t predicted, uint64_t actual)
{
    return applied && noFault && (!addressValid || predicted != actual);
}

enum class SmbDataPath { None, Queue, Register };

inline SmbDataPath
smbDataPath(bool queueReady, bool allowRegister, bool storeCommitted,
            bool sourceValid, bool sourceReady)
{
    if (queueReady)
        return SmbDataPath::Queue;
    if (allowRegister && !storeCommitted && sourceValid && sourceReady)
        return SmbDataPath::Register;
    return SmbDataPath::None;
}

} // namespace gem5::valuepred
#endif
