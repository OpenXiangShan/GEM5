#ifndef __CPU_O3_LOAD_PATTERN_SAMPLER_HH__
#define __CPU_O3_LOAD_PATTERN_SAMPLER_HH__

#include <memory>
#include <string>
#include <unordered_map>

#include "cpu/valuepred/valuepred_metadata.hh"

namespace gem5::o3
{

struct OracleRecord : valuepred::VPPredictionRecord
{
    bool verified = false;
};

class LoadSampler
{
  public:
    using Record = valuepred::VPPredictionRecord;
    virtual ~LoadSampler() = default;
    virtual std::unique_ptr<Record> snapshot(Addr pc) const = 0;
    virtual bool selected(const Record *record) const = 0;
    virtual void commit(Addr pc, RegVal value, const Record *record) = 0;
    virtual void reset() = 0;
    virtual void dump() const = 0;
};

class LoadPatternSampler final : public LoadSampler
{
  public:
    LoadPatternSampler(unsigned size, double threshold, const std::string &classes);
    ~LoadPatternSampler() override;
    std::unique_ptr<Record> snapshot(Addr pc) const override;
    bool selected(const Record *record) const override;
    void commit(Addr pc, RegVal value, const Record *record) override;
    void reset() override;
    void dump() const override;

  private:
    struct Entry;
    const unsigned window;
    const double threshold;
    unsigned enabled = 0;
    std::unordered_map<Addr, std::unique_ptr<Entry>> entries;
};

} // namespace gem5::o3
#endif
