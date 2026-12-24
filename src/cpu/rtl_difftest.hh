#ifndef __CPU_RTL_DIFFTEST_HH__
#define __CPU_RTL_DIFFTEST_HH__

#include <string>

// Keep this versioned C ABI byte-for-byte identical to the RTL project's
// src/test/csrc/difftest/embedded/rtl_difftest.h. No generated RTL headers
// or C++ runtime types cross the shared-library boundary.
#include "cpu/rtl_difftest_abi.h"

namespace gem5
{

class RtlDifftest
{
  public:
    explicit RtlDifftest(const std::string &library);
    ~RtlDifftest();
    void initialize(const std::string &reference, uint64_t base, uint64_t size,
                    const uint8_t *memory, const rtl_difftest_state &state,
                    bool embedded_restorer);
    void step(rtl_difftest_event event, const rtl_difftest_state &state);
    void sbuffer(uint64_t address, const uint8_t *data, uint64_t mask);
    void finish();
    uint64_t checkedCommits() const { return commits; }

  private:
    void check(int status, const char *operation);
    void *libraryHandle = nullptr;
    rtl_difftest_handle *checker = nullptr;
    uint64_t sequence = 0;
    uint64_t commits = 0;
    bool finished = false;
    enum class BootStage { Raw, Restorer, AwaitGuest, Guest };
    BootStage bootStage = BootStage::Raw;
    decltype(&rtl_difftest_get_abi_version) getVersion;
    decltype(&rtl_difftest_build_info) buildInfo;
    decltype(&rtl_difftest_create) create;
    decltype(&rtl_difftest_load_memory) loadMemory;
    decltype(&rtl_difftest_initialize) initializeState;
    decltype(&rtl_difftest_step) stepEvent;
    decltype(&rtl_difftest_sbuffer) sbufferEvent;
    decltype(&rtl_difftest_finish) finishChecker;
    decltype(&rtl_difftest_last_error) lastError;
    decltype(&rtl_difftest_destroy) destroy;
};

} // namespace gem5
#endif
