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
    PARAMS(XSSequencer);
    explicit XSSequencer(const XSSequencerParams &p);
    void init() override;
    void finishReadRefill(Addr line, const RequestPtr &req) override;

  protected:
    void notifyLocalWrite(PacketPtr pkt) override;
    void llscLoadLinked(Addr address, ContextID context) override;
    bool llscStoreConditional(Addr address, ContextID context) override;

  private:
    void sendRefillHint(Addr line, const RequestPtr &req);
    void observeRefill(const Message &message, Tick arrival);
    struct HintedRead
    {
        RequestPtr request;
        MemResponsePort *port;
    };
    std::unordered_map<Addr, HintedRead> hintedReads;

    // A cache entry carries the shared monitor bit. These records identify
    // which harts reserved that incarnation of the line.
    std::unordered_map<ContextID, Addr> reservations;
    void releaseReservation(ContextID context);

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
