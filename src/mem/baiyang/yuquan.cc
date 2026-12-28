#include <algorithm>
#include <array>
#include <cassert>
#include <cstdlib>
#include <string>

#include "VYuQuanDualChannel.h"
#include "base/logging.hh"
#include "dfi/dfi_handshake_fsm.h"
#include "mem/baiyang/baiyang.hh"

namespace gem5::memory
{

namespace
{

struct Channel
{
    dfi::dfi_handshake_fsm fsm;

    explicit Channel(const char *mapping) : fsm(mapping) {}
    dfi::dfi_output_drive resp{};

    void
    sample(uint32_t freq, uint32_t update, uint32_t lp, uint32_t valid,
           uint32_t kind, uint32_t rank, uint32_t bank,
           uint64_t arg0, uint64_t arg1, uint32_t rd_en, uint32_t wr_en,
           uint32_t mask, const std::array<uint64_t, 4> &data)
    {
        fsm.begin_core_cycle(freq, update, lp, resp);
        for (unsigned phase = 0; phase < 2; ++phase) {
            if (!(valid & (1U << phase)))
                continue;
            const auto r = (rank >> (phase * 2)) & 3;
            const auto b = (bank >> (phase * 4)) & 15;
            const uint32_t a0 = arg0 >> (phase * 32);
            const uint32_t a1 = arg1 >> (phase * 32);
            // Encodings are defined by YuQuanChannelBridge.decodeDfiPhase.
            switch ((kind >> (phase * 4)) & 15) {
              case 1: fsm.on_active(phase, r, b, a0); break;
              case 2: fsm.on_read(phase, r, b, a0); break;
              case 3: fsm.on_write(phase, r, b, a0); break;
              case 4: fsm.on_precharge(phase, r, b, a0); break;
              case 5: fsm.on_refresh(phase, r); break;
              case 6: fsm.on_mrs(phase, r, a0, a1); break;
              case 7: fsm.on_zq(phase, r); break;
              default: panic("Unexpected YuQuan DFI command");
            }
        }
        dfi::dfi_data_sample in{rd_en, wr_en, mask, {}};
        if (fsm.needs_write_data()) {
            for (unsigned i = 0; i < data.size(); ++i) {
                in.wrdata[2 * i] = data[i];
                in.wrdata[2 * i + 1] = data[i] >> 32;
            }
        }
        fsm.end_core_cycle(in, resp);
    }

    uint64_t word(unsigned i) const
    {
        return uint64_t(resp.rddata[2 * i]) |
               (uint64_t(resp.rddata[2 * i + 1]) << 32);
    }
};

} // anonymous namespace

struct YuQuan::Model
{
    VerilatedContext context;
    VYuQuanDualChannel rtl;
    std::array<Channel, 2> dfi;

    unsigned resetCycles = 20;
    Payload writePayload;
    void driveWriteBeat(unsigned beat)
    {
        const unsigned off = BeatBytes * beat;
        rtl.io_axi_w_bits_strb = writePayload.mask >> off;
        for (unsigned i = 0; i < 8; ++i) {
            uint32_t word = 0;
            for (unsigned j = 0; j < 4; ++j)
                word |= uint32_t(writePayload.bytes[off + i*4 + j]) << (j*8);
            rtl.io_axi_w_bits_data[i] = word;
        }
    }

    static void
    configureMapping(const char *mapping)
    {
        // Keep conflicting overrides visible without mutating the host
        // environment shared with other loaded simulators.
        fatal_if(std::getenv("MC_DFI_RAM_SIZE"),
                 "Baiyang uses the pinned 32 GiB MAP3 address space; "
                 "unset MC_DFI_RAM_SIZE");
        const char *existing = std::getenv("MC_ADDRESS_MAPPING");
        fatal_if(existing && std::string(existing) != mapping,
                 "Baiyang uses the pinned MAP3 file; unset MC_ADDRESS_MAPPING");
    }

    Model(uint64_t base, uint64_t size, const char *mapping,
          void *memory, Read read, Write write)
        : rtl((context.threads(1), &context)),
          dfi{Channel(mapping), Channel(mapping)}
    {
        for (unsigned c = 0; c < dfi.size(); ++c) {
            auto &channel = dfi[c];
            channel.fsm.set_channel(c);
            fatal_if(!channel.fsm.bind_memory_backend(
                         base, size, memory, read, write),
                     "Unable to bind Baiyang DFI channel %u", c);
            channel.fsm.reset(channel.resp);
        }

        rtl.io_axi_aw_valid = rtl.io_axi_ar_valid = rtl.io_axi_w_valid = 0;
        rtl.io_axi_aw_bits_id = rtl.io_axi_ar_bits_id = 0;
        rtl.io_axi_aw_bits_addr = rtl.io_axi_ar_bits_addr = 0;
        rtl.io_axi_aw_bits_len = rtl.io_axi_ar_bits_len = 1;
        rtl.io_axi_aw_bits_size = rtl.io_axi_ar_bits_size = 5;
        rtl.io_axi_aw_bits_burst = rtl.io_axi_ar_bits_burst = 1;
        rtl.io_axi_aw_bits_qos = rtl.io_axi_ar_bits_qos = 0;
        rtl.io_axi_aw_bits_user = rtl.io_axi_ar_bits_user = 0;
        rtl.io_axi_b_ready = rtl.io_axi_r_ready = 1;
        rtl.io_axi_w_bits_user = rtl.io_axi_w_bits_last = 0;
        rtl.io_axi_w_bits_strb = ~0U;
        for (unsigned i = 0; i < 8; ++i)
            rtl.io_axi_w_bits_data[i] = 0;
        driveDfi();
    }

    ~Model() { rtl.final(); }

    // Only the generated port names differ across the two channels.
#define DFI(c, name) rtl.io_dfi_ ## c ## _ ## name
#define SAMPLE(c) dfi[c].sample(                                          \
    DFI(c, req_frequency), DFI(c, req_ctrlupdReq), DFI(c, req_lpReq),        \
    DFI(c, req_cmdValid), DFI(c, req_cmdKind), DFI(c, req_cmdRank),           \
    DFI(c, req_cmdBank), DFI(c, req_cmdArg0), DFI(c, req_cmdArg1),            \
    DFI(c, req_rddataEn), DFI(c, req_wrdataEn), DFI(c, req_wrdataMask),       \
    {DFI(c, req_wrdata_w0), DFI(c, req_wrdata_w1),                           \
     DFI(c, req_wrdata_w2), DFI(c, req_wrdata_w3)})
#define DRIVE(c) do {                                                      \
    DFI(c, resp_ctrlupdAck) = dfi[c].resp.ctrlupd_ack;                      \
    DFI(c, resp_lpAck) = dfi[c].resp.lp_ack;                               \
    DFI(c, resp_rddataValid) = dfi[c].resp.rddata_valid;                    \
    DFI(c, resp_rddataDbiN) = dfi[c].resp.rddata_dbi;                       \
    DFI(c, resp_rddata_w0) = dfi[c].word(0);                               \
    DFI(c, resp_rddata_w1) = dfi[c].word(1);                               \
    DFI(c, resp_rddata_w2) = dfi[c].word(2);                               \
    DFI(c, resp_rddata_w3) = dfi[c].word(3);                               \
} while (false)

    void driveDfi()
    {
        DRIVE(0);
        DRIVE(1);
    }

    Responses step()
    {
        rtl.reset = resetCycles != 0;
        rtl.clock = rtl.io_mcClk = 0;
        rtl.eval();
        const bool mc_edge = rtl.io_mcClkEn;
        const bool aw = rtl.io_axi_aw_valid && rtl.io_axi_aw_ready;
        const bool w = rtl.io_axi_w_valid && rtl.io_axi_w_ready;
        const bool ar = rtl.io_axi_ar_valid && rtl.io_axi_ar_ready;
        Responses responses;
        if (rtl.io_axi_b_valid) {
            panic_if(rtl.io_axi_b_bits_resp, "Baiyang AXI write failed");
            responses.write = rtl.io_axi_b_bits_id;
        }
        if (rtl.io_axi_r_valid) {
            panic_if(rtl.io_axi_r_bits_resp, "Baiyang AXI read failed");
            auto &beat = responses.read.emplace();
            beat.id = rtl.io_axi_r_bits_id;
            beat.last = rtl.io_axi_r_bits_last;
            for (unsigned i = 0; i < beat.data.size(); ++i)
                beat.data[i] = rtl.io_axi_r_bits_data[i];
        }

        // Match XiangShan's Verilator DPI NBA timing: sample at the edge,
        // but do not expose the new DFI outputs to RTL until after it.
        if (mc_edge && !resetCycles) {
            SAMPLE(0);
            SAMPLE(1);
        }
        rtl.clock = 1;
        rtl.io_mcClk = mc_edge;
        rtl.eval();
        if (mc_edge)
            driveDfi();

        if (resetCycles)
            --resetCycles;
        if (aw)
            rtl.io_axi_aw_valid = 0;
        if (ar)
            rtl.io_axi_ar_valid = 0;
        if (w) {
            // On a two-beat burst WLAST already tracks which beat is on W.
            rtl.io_axi_w_valid = !rtl.io_axi_w_bits_last;
            rtl.io_axi_w_bits_last = 1;
            if (rtl.io_axi_w_valid)
                driveWriteBeat(1);
        }
        return responses;
    }
#undef DRIVE
#undef SAMPLE
#undef DFI
};

YuQuan::YuQuan(uint64_t base, uint64_t size, const char *mapping,
               void *memory, Read read, Write write)
{
    Model::configureMapping(mapping);
    model = std::make_unique<Model>(base, size, mapping, memory, read, write);
}

YuQuan::~YuQuan() = default;

bool
YuQuan::dataIdle() const
{
    return std::all_of(model->dfi.begin(), model->dfi.end(),
        [](const Channel &c) { return c.fsm.data_idle(); });
}

bool YuQuan::ready() const { return model->rtl.io_trainingOver; }
YuQuan::Responses YuQuan::step() { return model->step(); }

bool
YuQuan::canStart(bool write) const
{
    const auto &rtl = model->rtl;
    return write ? !rtl.io_axi_aw_valid && !rtl.io_axi_w_valid
                 : !rtl.io_axi_ar_valid;
}

void
YuQuan::start(uint64_t addr, bool write, unsigned id, const Payload &payload,
              unsigned bytes)
{
    assert(bytes && bytes <= LineBytes && !(bytes & (bytes - 1)));
    assert(canStart(write) && ready() && addr % bytes == 0 &&
           id < (1U << 18));
    auto &rtl = model->rtl;
    const bool single = bytes <= BeatBytes;
    const unsigned size = __builtin_ctz(std::min(bytes, BeatBytes));
    if (write) {
        rtl.io_axi_aw_bits_addr = addr;
        rtl.io_axi_aw_bits_len = !single;
        rtl.io_axi_aw_bits_size = size;
        rtl.io_axi_aw_bits_id = id;
        rtl.io_axi_aw_valid = rtl.io_axi_w_valid = 1;
        rtl.io_axi_w_bits_last = single;
        model->writePayload = payload;
        model->driveWriteBeat((addr % LineBytes) / BeatBytes);
    } else {
        rtl.io_axi_ar_bits_addr = addr;
        rtl.io_axi_ar_bits_len = !single;
        rtl.io_axi_ar_bits_size = size;
        rtl.io_axi_ar_bits_id = id;
        rtl.io_axi_ar_valid = 1;
    }
}

} // namespace gem5::memory
