#ifndef __CPU_O3_SMT_PROGRESS_HH__
#define __CPU_O3_SMT_PROGRESS_HH__

#include <array>
#include <cstdint>
#include <iosfwd>

namespace gem5
{
namespace o3
{

/** Stream dual-thread commit counts in fixed core-cycle windows. */
class SmtProgressSampler
{
  public:
    using Counts = std::array<uint64_t, 2>;

    SmtProgressSampler(unsigned interval, std::ostream &output);
    void tick(Counts committed, std::array<bool, 2> active);
    void idle(uint64_t cycles);
    void dump();
    void reset();

  private:
    void writeWindow();
    void advance(uint64_t cycles);

    const unsigned interval;
    std::ostream &out;
    uint64_t epoch = 0;
    uint64_t windowId = 0;
    uint64_t start = 0;
    Counts cumulative{};
    struct Window
    {
        uint64_t cycles = 0;
        Counts committed{};
        Counts active{};
        uint64_t bothActive = 0;
        Counts noProgress{};
    } window;
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_SMT_PROGRESS_HH__
