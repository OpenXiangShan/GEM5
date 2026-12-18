#ifndef __CPU_PRED_BTB_CALL_STACK_HISTORY_HH__
#define __CPU_PRED_BTB_CALL_STACK_HISTORY_HH__

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <vector>

namespace gem5::branch_prediction::btb_pred
{

// Keep a conditional-direction history for each of the eight most recent
// call frames. A fetch target checkpoints the cursor before its prediction.
class CallStackHistory
{
  public:
    struct Checkpoint
    {
        uint64_t cursor = 0;
        unsigned top = 0;
    };

    void sizeForWindow(unsigned targets)
    {
        // A taken call can change both the parent and the new child.
        journal.resize(std::max<size_t>(256, 2ULL * targets));
    }

    Checkpoint checkpoint() const { return {cursor, top}; }
    uint64_t current() const { return frames[top]; }
    void clear()
    {
        frames.fill(0);
        cursor = 0;
        top = 0;
    }

    void advance(unsigned count, bool taken, bool unconditional,
                 bool call, bool ret)
    {
        uint64_t next = (count >= 47 ? 0 : current() << count) | taken;
        if (unconditional)
            next = (next << 1) | 1;
        write(top, next);
        if (ret)
            top = (top + frames.size() - 1) % frames.size();
        if (call) {
            top = (top + 1) % frames.size();
            write(top, 0);
        }
    }

    void restore(Checkpoint saved)
    {
        assert(saved.cursor <= cursor && cursor - saved.cursor <= journal.size());
        while (cursor > saved.cursor) {
            const auto &undo = journal[--cursor % journal.size()];
            frames[undo.frame] = undo.value;
        }
        top = saved.top;
    }

  private:
    struct Undo { uint64_t value; unsigned frame; };
    std::array<uint64_t, 8> frames{};
    std::vector<Undo> journal = std::vector<Undo>(256);
    uint64_t cursor = 0;
    unsigned top = 0;

    void write(unsigned frame, uint64_t value)
    {
        value &= (uint64_t{1} << 47) - 1;
        if (frames[frame] != value) {
            journal[cursor++ % journal.size()] = {frames[frame], frame};
            frames[frame] = value;
        }
    }
};

} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_CALL_STACK_HISTORY_HH__
