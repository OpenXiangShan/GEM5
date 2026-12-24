#ifndef __CPU_O3_LOAD_PATTERN_SAMPLER_HH__
#define __CPU_O3_LOAD_PATTERN_SAMPLER_HH__

#include <memory>
#include <unordered_map>

#include "cpu/valuepred/valuepred_metadata.hh"

namespace gem5::o3
{

class LoadPatternSampler
{
  public:
    LoadPatternSampler(unsigned size, double threshold);
    ~LoadPatternSampler();
    using Record = valuepred::VPPredictionRecord;
    std::unique_ptr<Record> snapshot(Addr pc) const;
    void commit(Addr pc, RegVal value, const Record *record);
    void reset();
    void dump() const;

  private:
    struct Entry;
    const unsigned window;
    const double threshold;
    std::unordered_map<Addr, std::unique_ptr<Entry>> entries;
};

} // namespace gem5::o3
#endif
