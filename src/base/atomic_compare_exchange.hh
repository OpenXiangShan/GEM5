// SPDX-License-Identifier: BSD-3-Clause
#ifndef __BASE_ATOMIC_COMPARE_EXCHANGE_HH__
#define __BASE_ATOMIC_COMPARE_EXCHANGE_HH__

#include <array>
#include <cstring>
#include <type_traits>

#include "base/amo.hh"

namespace gem5
{

// Record the comparison at the point of execution. A successful exchange
// can write the same bytes that were already in memory.
class AtomicCompareExchange final : public AtomicOpFunctor
{
  public:
    template<class T>
    AtomicCompareExchange(const T &expected, const T &desired)
        : size(sizeof(T))
    {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= 16);
        std::memcpy(compare.data(), &expected, size);
        std::memcpy(replacement.data(), &desired, size);
    }

    void operator()(uint8_t *data) override
    {
        exchanged = std::memcmp(data, compare.data(), size) == 0;
        if (exchanged)
            std::memcpy(data, replacement.data(), size);
    }

    AtomicOpFunctor *clone() override { return new AtomicCompareExchange(*this); }
    bool didExchange() const { return exchanged; }

  private:
    const size_t size;
    std::array<uint8_t, 16> compare{}, replacement{};
    bool exchanged = false;
};

} // namespace gem5

#endif // __BASE_ATOMIC_COMPARE_EXCHANGE_HH__
