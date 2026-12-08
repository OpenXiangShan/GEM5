#ifndef __CPU_PRED_BTB_HISTORY_SNAPSHOT_HH__
#define __CPU_PRED_BTB_HISTORY_SNAPSHOT_HH__

#include <iterator>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <boost/dynamic_bitset.hpp>

namespace gem5
{
namespace branch_prediction
{
namespace btb_pred
{

// Store local histories in one inline block instead of allocating each row.
class LocalHistorySnapshot
{
    using History = boost::dynamic_bitset<>;
    boost::container::small_vector<History::block_type, 32> blocks;

  public:
    LocalHistorySnapshot &
    operator=(const std::vector<History> &histories)
    {
        blocks.clear();
        if (!histories.empty())
            blocks.reserve(histories.size() * histories.front().num_blocks());
        for (const auto &history : histories) {
            boost::to_block_range(history, std::back_inserter(blocks));
        }
        return *this;
    }

    void restore(std::vector<History> &histories) const
    {
        auto begin = blocks.begin();
        for (auto &history : histories) {
            auto end = begin + history.num_blocks();
            boost::from_block_range(begin, end, history);
            begin = end;
        }
    }
};

} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5

#endif // __CPU_PRED_BTB_HISTORY_SNAPSHOT_HH__
