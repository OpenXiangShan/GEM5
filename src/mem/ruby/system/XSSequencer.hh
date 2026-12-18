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
    ~XSSequencer() override;
    void init() override;
    int outstandingCount() const override
    {
        return Sequencer::outstandingCount() + hintedReads.size();
    }
    void readCallback(Addr address, DataBlock &data,
                      bool externalHit = false,
                      MachineType mach = MachineType_NUM,
                      Cycles initialRequestTime = Cycles(0),
                      Cycles forwardRequestTime = Cycles(0),
                      Cycles firstResponseTime = Cycles(0)) override;

  protected:
    void notifyLocalWrite(PacketPtr pkt) override;
    void llscLoadLinked(Addr address, ContextID context) override;
    bool llscStoreConditional(Addr address, ContextID context) override;

  private:
    void sendRefillHint(Addr line);
    void clearReadRefill(Addr line);
    void observeRefill(const Message &message, Tick arrival);
    const Cycles refillBusHoldCycles;
    struct HintedRead
    {
        RequestPtr request;
        MemResponsePort *port = nullptr;
        // Non-owning while queued. The event queue deletes it on dispatch
        // or cancellation. Null between sending the hint and the callback.
        Event *pending = nullptr;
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
