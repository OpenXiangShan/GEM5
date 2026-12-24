#include "cpu/rtl_difftest.hh"

#include <dlfcn.h>

#include <algorithm>

#include "base/logging.hh"

namespace gem5
{

RtlDifftest::RtlDifftest(const std::string &library)
{
    libraryHandle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    fatal_if(!libraryHandle, "Cannot load RTL DiffTest checker %s: %s",
             library, dlerror());
#define LOAD_API(member, symbol) \
    member = reinterpret_cast<decltype(member)>(dlsym(libraryHandle, #symbol)); \
    fatal_if(!member, "RTL DiffTest library lacks %s", #symbol)
    LOAD_API(getVersion, rtl_difftest_get_abi_version);
    fatal_if(getVersion() != RTL_DIFFTEST_ABI_VERSION,
             "RTL DiffTest ABI %u does not match GEM5 ABI %u",
             getVersion(), RTL_DIFFTEST_ABI_VERSION);
    LOAD_API(buildInfo, rtl_difftest_build_info);
    LOAD_API(create, rtl_difftest_create);
    LOAD_API(loadMemory, rtl_difftest_load_memory);
    LOAD_API(initializeState, rtl_difftest_initialize);
    LOAD_API(stepEvent, rtl_difftest_step);
    LOAD_API(sbufferEvent, rtl_difftest_sbuffer);
    LOAD_API(finishChecker, rtl_difftest_finish);
    LOAD_API(lastError, rtl_difftest_last_error);
    LOAD_API(destroy, rtl_difftest_destroy);
#undef LOAD_API
    inform("RTL DiffTest checker: %s\n", buildInfo());
}

RtlDifftest::~RtlDifftest()
{
    if (checker)
        destroy(checker);
    if (libraryHandle)
        dlclose(libraryHandle);
}

void
RtlDifftest::check(int status, const char *operation)
{
    fatal_if(status != RTL_DIFFTEST_OK,
             "RTL DiffTest %s failed (status %d): %s", operation, status,
             checker ? lastError(checker) : "checker not initialized");
}

void
RtlDifftest::initialize(const std::string &reference, uint64_t base,
                      uint64_t size, const uint8_t *memory,
                      const rtl_difftest_state &state, bool embedded_restorer)
{
    fatal_if(checker, "RTL DiffTest initialized twice");
    if (embedded_restorer) {
        void *ref = dlopen(reference.c_str(), RTLD_NOW | RTLD_LOCAL);
        fatal_if(!ref, "Cannot open RTL DiffTest reference %s: %s",
                 reference, dlerror());
        const auto marker = static_cast<const uint32_t *>(
            dlsym(ref, "RTL_DIFFTEST_REF_GCB_CAPABLE"));
        const bool gcb_capable = marker && *marker == 1;
        dlclose(ref);
        fatal_if(!gcb_capable, "GCB restore requires a paired RTL DiffTest "
                 "reference with Sv48 and Smstateen: %s", reference);
    }
    rtl_difftest_config config{};
    config.abi_version = RTL_DIFFTEST_ABI_VERSION;
    config.struct_size = sizeof(config);
    config.reference_so = reference.c_str();
    config.ram_base = base;
    config.ram_size = size;
    char error[1024]{};
    const auto status = create(&config, &checker, error, sizeof(error));
    fatal_if(status != RTL_DIFFTEST_OK,
             "Cannot create RTL DiffTest checker: %s", error);
    constexpr uint64_t ChunkSize = 1024 * 1024;
    for (uint64_t offset = 0; offset < size; offset += ChunkSize) {
        const auto bytes = std::min(ChunkSize, size - offset);
        check(loadMemory(checker, base + offset, memory + offset, bytes),
              "load initial memory");
    }
    check(initializeState(checker, &state), "initialize pre-execution state");
    bootStage = embedded_restorer ? BootStage::Restorer : BootStage::Raw;
    inform("RTL DiffTest initialized at PC %#lx with %lu bytes of RAM\n",
           state.pc, size);
}

void
RtlDifftest::step(rtl_difftest_event event, const rtl_difftest_state &state)
{
    event.struct_size = sizeof(event);
    event.sequence = ++sequence;
    const auto status = stepEvent(checker, &event, &state);
    fatal_if(status != RTL_DIFFTEST_OK,
             "RTL DiffTest step failed (status %d): %s\nchecked_commits=%lu",
             status, lastError(checker), commits);
    if (event.kind == RTL_DIFFTEST_COMMIT)
        commits += 1 + event.n_fused;
    if (event.kind != RTL_DIFFTEST_COMMIT || bootStage == BootStage::Raw ||
        bootStage == BootStage::Guest)
        return;

    if (sequence == 1)
        inform("RTL DiffTest GCB first commit: sequence=%lu pc=%#lx instruction=%#x\n",
               sequence, event.pc, event.instruction);
    if (bootStage == BootStage::Restorer && event.instruction == 0x30200073 &&
        state.csr.privilege_mode < 3) {
        inform("RTL DiffTest GCB mret: sequence=%lu pc=%#lx target=%#lx privilege=%u\n",
               sequence, event.pc, state.pc, unsigned(state.csr.privilege_mode));
        bootStage = BootStage::AwaitGuest;
    } else if (bootStage == BootStage::AwaitGuest && state.csr.privilege_mode < 3) {
        inform("RTL DiffTest GCB guest commit: sequence=%lu pc=%#lx instruction=%#x privilege=%u\n",
               sequence, event.pc, event.instruction, unsigned(state.csr.privilege_mode));
        bootStage = BootStage::Guest;
    }
}

void
RtlDifftest::sbuffer(uint64_t address, const uint8_t *data, uint64_t mask)
{
    check(sbufferEvent(checker, address, data, mask), "Sbuffer write");
}

void
RtlDifftest::finish()
{
    if (!checker || finished)
        return;
    rtl_difftest_stats stats{};
    check(finishChecker(checker, &stats), "finish");
    finished = true;
    inform("RTL DiffTest: %lu commits, %lu exceptions, %lu interrupts, "
           "%lu integer MMIO synchronizations, %lu counter synchronizations, "
           "%lu events\n",
           stats.commits, stats.exceptions, stats.interrupts,
           stats.mmio_skips, stats.counter_skips, sequence);
    inform("RTL DiffTest: %lu stores, %lu Sbuffer writes\n",
           stats.stores, stats.sbuffer_writes);
}

} // namespace gem5
