// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_RUBY_SYSTEM_XSSEQUENCER_HH__
#define __MEM_RUBY_SYSTEM_XSSEQUENCER_HH__

#include "mem/ruby/system/Sequencer.hh"
#include "params/XSSequencer.hh"

namespace gem5::ruby
{

class XSSequencer : public Sequencer
{
  public:
    explicit XSSequencer(const XSSequencerParams &p);

  protected:
    void notifyLocalWrite(PacketPtr pkt) override;

  private:
    struct WriteStats : public statistics::Group
    {
        explicit WriteStats(statistics::Group *parent);
        statistics::Scalar stores;
        statistics::Scalar storeConditionals;
        statistics::Scalar atomics;
    } writeStats;
};

} // namespace gem5::ruby

#endif // __MEM_RUBY_SYSTEM_XSSEQUENCER_HH__
