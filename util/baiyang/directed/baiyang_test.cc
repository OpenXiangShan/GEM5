#include <algorithm>
#include <memory>

#include "base/logging.hh"
#include "directed/baiyang_test.hh"
#include "mem/packet_access.hh"
#include "params/BaiyangTest.hh"
#include "sim/sim_exit.hh"
#include "sim/system.hh"

namespace gem5
{

namespace
{
constexpr unsigned Lines = 24;
constexpr unsigned Line = 64;
constexpr uint8_t Value = 0x37;
constexpr uint8_t Update = 0xba;
constexpr uint8_t FunctionalValue = 0xee;
}

BaiyangTest::TestPort::TestPort(BaiyangTest &owner)
    : RequestPort(owner.name() + ".port"), owner(owner)
{}

bool BaiyangTest::TestPort::recvTimingResp(PacketPtr pkt)
{
    return owner.response(pkt);
}

void BaiyangTest::TestPort::recvReqRetry()
{
    panic_if(!owner.requestBlocked, "Unexpected request retry");
    owner.requestBlocked = false;
    ++owner.requestRetries;
    owner.pump();
}

BaiyangTest::BaiyangTest(const BaiyangTestParams &p)
    : SimObject(p), port(*this),
      startEvent([this] { begin(); }, name()),
      retryEvent([this] { port.sendRetryResp(); }, name()),
      finishEvent([] { exitSimLoop("Baiyang directed PASS"); }, name()),
      requestor(p.system->getRequestorId(this)), base(p.base), restore(p.restore)
{}

Port &
BaiyangTest::getPort(const std::string &name, PortID id)
{
    return name == "port" ? port : SimObject::getPort(name, id);
}

void BaiyangTest::startup() { schedule(startEvent, curTick()); }

DrainState
BaiyangTest::drain()
{
    return outstanding || !waiting.empty() ? DrainState::Draining
                                           : DrainState::Drained;
}

PacketPtr
BaiyangTest::packet(Addr addr, unsigned size, bool write)
{
    auto req = std::make_shared<Request>(addr, size, Request::Flags(), requestor);
    auto *pkt = new Packet(req, write ? MemCmd::WriteReq : MemCmd::ReadReq);
    pkt->allocate();
    return pkt;
}

void
BaiyangTest::check(PacketPtr pkt, bool patched) const
{
    const auto *data = pkt->getConstPtr<uint8_t>();
    for (unsigned i = 0; i < pkt->getSize(); ++i) {
        const auto offset = pkt->getAddr() + i - base;
        uint8_t expected = Value;
        if (offset >= 60 && offset < 68 && (offset & 1) == 0)
            expected = Update;
        if (offset >= 2 * Line && offset < 4 * Line &&
            (offset % Line == 2 || (offset % Line >= 40 && offset % Line < 48)))
            expected = uint8_t(offset ^ 0xa5);
        if (patched && offset == 62)
            expected = FunctionalValue;
        panic_if(data[i] != expected,
                 "Baiyang data %#x != %#x at offset %#x", data[i], expected,
                 offset);
    }
}

void
BaiyangTest::enqueueReads()
{
    for (unsigned i = 0; i < Lines; ++i)
        waiting.push_back(packet(base + i * Line, Line, false));
}

void
BaiyangTest::begin()
{
    if (restore) {
        auto pkt = std::unique_ptr<Packet>(packet(base, 2 * Line, false));
        port.sendFunctional(pkt.get());
        check(pkt.get(), true);
    } else {
        // Cross a line/channel in one Packet, then overlap with a masked
        // write and a dependent timing read. The rest stress independent IDs.
        auto *initial = packet(base, 2 * Line, true);
        std::fill_n(initial->getPtr<uint8_t>(), 2 * Line, Value);
        waiting.push_back(initial);
        auto *partial = packet(base + 60, 8, true);
        std::fill_n(partial->getPtr<uint8_t>(), 8, Update);
        partial->req->setByteEnable({true, false, true, false,
                                     true, false, true, false});
        waiting.push_back(partial);
        waiting.push_back(packet(base, 2 * Line, false));
        for (unsigned i = 2; i < Lines; ++i) {
            auto *write = packet(base + i * Line, Line, true);
            std::fill_n(write->getPtr<uint8_t>(), Line, Value);
            waiting.push_back(write);
            if (i == 2 || i == 3) {
                for (unsigned size : {1U, 8U}) {
                    const Addr off = i * Line + (size == 1 ? 2 : 40);
                    auto *narrow = packet(base + off, size, true);
                    for (unsigned j = 0; j < size; ++j)
                        narrow->getPtr<uint8_t>()[j] = uint8_t((off + j) ^ 0xa5);
                    waiting.push_back(narrow);
                    waiting.push_back(packet(base + off, size, false));
                }
            }
        }
    }
    enqueueReads();
    pump();
}

void
BaiyangTest::pump()
{
    while (!waiting.empty() && !requestBlocked) {
        if (!port.sendTimingReq(waiting.front())) {
            requestBlocked = true;
            return;
        }
        waiting.pop_front();
        ++outstanding;
    }
}

bool
BaiyangTest::response(PacketPtr pkt)
{
    if (!heldResponse && pkt->isRead() && pkt->getAddr() == base) {
        heldResponse = true;
        if (!restore) {
            // A functional masked write must also update this held response.
            auto patch = std::unique_ptr<Packet>(packet(base + 62, 2, true));
            std::fill_n(patch->getPtr<uint8_t>(), 2, FunctionalValue);
            patch->req->setByteEnable({true, false});
            // The queue reinserts this packet after sendTimingResp returns.
            schedule(new EventFunctionWrapper(
                [this, patch = patch.release()] {
                    port.sendFunctional(patch);
                    delete patch;
                }, name(), true), curTick() + 1);
        }
        schedule(retryEvent, curTick() + 100'000);
        return false;
    }
    if (pkt->isRead())
        check(pkt, true);
    delete pkt;
    --outstanding;
    if (!outstanding && waiting.empty()) {
        panic_if(!heldResponse || !requestRetries,
                 "Test failed to exercise both retry paths");
        if (drainState() == DrainState::Draining)
            signalDrainDone();
        schedule(finishEvent, curTick() + 1);
    }
    return true;
}

} // namespace gem5
