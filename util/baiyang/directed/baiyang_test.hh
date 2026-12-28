#ifndef __BAIYANG_TEST_HH__
#define __BAIYANG_TEST_HH__

#include <deque>

#include "mem/port.hh"
#include "sim/eventq.hh"
#include "sim/sim_object.hh"

namespace gem5
{

struct BaiyangTestParams;

class BaiyangTest : public SimObject
{
  public:
    explicit BaiyangTest(const BaiyangTestParams &p);
    Port &getPort(const std::string &name,
                  PortID id = InvalidPortID) override;
    void startup() override;
    DrainState drain() override;

  private:
    class TestPort : public RequestPort
    {
      public:
        explicit TestPort(BaiyangTest &owner);
        bool recvTimingResp(PacketPtr pkt) override;
        void recvReqRetry() override;
      private:
        BaiyangTest &owner;
    };

    void begin();
    void pump();
    bool response(PacketPtr pkt);
    PacketPtr packet(Addr addr, unsigned size, bool write);
    void check(PacketPtr pkt, bool patched) const;
    void enqueueReads();

    TestPort port;
    EventFunctionWrapper startEvent, retryEvent, finishEvent;
    const RequestorID requestor;
    const Addr base;
    const bool restore;
    std::deque<PacketPtr> waiting;
    unsigned outstanding = 0;
    unsigned requestRetries = 0;
    bool requestBlocked = false;
    bool heldResponse = false;
};

} // namespace gem5
#endif
