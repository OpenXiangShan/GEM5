#include "cpu/difftest.hh"

#include <dlfcn.h>

#include <cstdio>
#include <cstdlib>

#include "arch/riscv/regs/misc.hh"
#include "base/trace.hh"
#include "cpu/nemu_common.hh"
#include "debug/ValueCommit.hh"

const char *reg_name[] = {
    "$0",     "ra",    "sp",       "gp",       "tp",      "t0",
    "t1",     "t2",    "s0",       "s1",       "a0",      "a1",
    "a2",     "a3",    "a4",       "a5",       "a6",      "a7",
    "s2",     "s3",    "s4",       "s5",       "s6",      "s7",
    "s8",     "s9",    "s10",      "s11",      "t3",      "t4",
    "t5",     "t6",
    "ft0",    "ft1",   "ft2",      "ft3",      "ft4",     "ft5",
    "ft6",    "ft7",   "fs0",      "fs1",      "fa0",     "fa1",
    "fa2",    "fa3",   "fa4",      "fa5",      "fa6",     "fa7",
    "fs2",    "fs3",   "fs4",      "fs5",      "fs6",     "fs7",
    "fs8",    "fs9",   "fs10",     "fs11",     "ft8",     "ft9",
    "ft10",   "ft11",
    "mode",   "mstatus","sstatus",  "mepc",    "sepc",    "mtval",
    "stval",  "mtvec",   "stvec",   "mcause",  "scause",  "satp",
    "mip",    "mie",     "mscratch","sscratch","mideleg", "medeleg",
    "this_pc",
    "v0",     "v1",    "v2",       "v3",       "v4",      "v5",
    "v6",     "v7",    "v8",       "v9",       "v10",     "v11",
    "v12",    "v13",   "v14",      "v15",      "v16",     "v17",
    "v18",    "v19",   "v20",      "v21",      "v22",     "v23",
    "v24",    "v25",   "v26",      "v27",      "v28",     "v29",
    "v30",    "v31"
    };

std::vector<uint64_t> skipCSRs;

namespace {

void *
openDiffTestHandle(const char *ref_so)
{
#if defined(__APPLE__)
    int flags = RTLD_LAZY | RTLD_LOCAL;
#if defined(RTLD_FIRST)
    flags |= RTLD_FIRST;
#endif
    warn("macOS does not support dlmopen/RTLD_DEEPBIND; difftest falls back "
         "to dlopen without Linux-equivalent symbol isolation and may behave "
         "differently from Linux.\n");
    return dlopen(ref_so, flags);
#else
    return dlmopen(LM_ID_NEWLM, ref_so, RTLD_LAZY | RTLD_DEEPBIND);
#endif
}

} // anonymous namespace

// CSR op Encoding:
//     #12
// | csrName | 0000 | 0000 | 0000 | 0111 | 0011 |
#define GetCSROPInstCode(csrName) (((uint64_t)csrName << 20) | 0x73UL)

void
skipPerfCntCsr()
{
    skipCSRs.push_back(GetCSROPInstCode(gem5::RiscvISA::CSR_MCYCLE));
    skipCSRs.push_back(GetCSROPInstCode(gem5::RiscvISA::CSR_MINSTRET));

    for (uint64_t counter = gem5::RiscvISA::CSR_MMHPMCOUNTER3;
                  counter <= gem5::RiscvISA::CSR_MMHPMCOUNTER31; counter++) {
        skipCSRs.push_back(GetCSROPInstCode(counter));
    }
    for (uint64_t counter = gem5::RiscvISA::CSR_MHPMCOUNTER03;
                  counter <= gem5::RiscvISA::CSR_MHPMCOUNTER31; counter++) {
        skipCSRs.push_back(GetCSROPInstCode(counter));
    }
    for (uint64_t counter = gem5::RiscvISA::CSR_MMCOUNTINHIBIT;
                  counter <= gem5::RiscvISA::CSR_MHPMEVENT31; counter++) {
        skipCSRs.push_back(GetCSROPInstCode(counter));
    }
    for (uint64_t counter = gem5::RiscvISA::CSR_CYCLE;
                  counter <= gem5::RiscvISA::CSR_HPMCOUNTER31; counter++) {
        skipCSRs.push_back(GetCSROPInstCode(counter));
    }
}

NemuProxy::NemuProxy(int coreid, const char *ref_so, bool enable_sdcard_diff, bool enable_mem_dedup, bool multi_core)
{
    handle = openDiffTestHandle(ref_so);
    printf("Using %s for difftest\n", ref_so);
    if (!handle) {
        printf("%s\n", dlerror());
        assert(0);
    }

    const auto *reg_size = static_cast<const unsigned *>(
        dlsym(handle, "DIFFTEST_REG_SIZE"));
    fatal_if(!reg_size,
             "NEMU REF %s does not export DIFFTEST_REG_SIZE", ref_so);
    fatal_if(*reg_size != sizeof(riscv64_CPU_regfile),
             "NEMU REF register size %u does not match GEM5 (%u). "
             "Use a reference with the matching register layout, "
             "including FCSR and any compiled Matrix CSR state",
             *reg_size, sizeof(riscv64_CPU_regfile));
    // The separate Spike backend does not implement this NEMU CSR layout.
    refHasFcsr = true;
    inform("NEMU register state: %u bytes, FCSR comparison enabled\n",
           *reg_size);

    refGetPmem = (uint8_t *(*)())dlsym(handle, "get_pmem");
    if (enable_mem_dedup) {
        this->ref_get_backed_memory =
            (void (*)(void *backed_mem, size_t n))dlsym(handle, "difftest_get_backed_memory");
        fatal_if(!ref_get_backed_memory || !refGetPmem,
                 "NEMU REF lacks the memory attachment verification API");
    }

    this->memcpy = (void (*)(paddr_t, void *, size_t, bool))dlsym(
        handle, "difftest_memcpy");
    assert(this->memcpy);

    this->memcpy_init = (void (*)(paddr_t, void *, size_t, bool))dlsym(
        handle, "difftest_memcpy_init");
    if (this->memcpy_init == nullptr) {
        warn("difftest_memcpy_init not found, using difftest_memcpy instead");
        this->memcpy_init = this->memcpy;
    }
    assert(this->memcpy_init);

    regcpy = (void (*)(void *, bool))dlsym(handle, "difftest_regcpy");
    assert(regcpy);

    csrcpy = (void (*)(void *, bool))dlsym(handle, "difftest_csrcpy");
    assert(csrcpy);

    uarchstatus_cpy =
        (void (*)(void *, bool))dlsym(handle, "difftest_uarchstatus_cpy");
    assert(uarchstatus_cpy);

    exec = (void (*)(uint64_t))dlsym(handle, "difftest_exec");
    assert(exec);

    guided_exec = (vaddr_t(*)(void *))dlsym(handle, "difftest_guided_exec");
    assert(guided_exec);

    update_config = (vaddr_t(*)(void *))dlsym(handle, "update_dynamic_config");
    assert(update_config);

    store_commit = (int (*)(uint64_t *, uint64_t *, uint8_t *))dlsym(
        handle, "difftest_store_commit");
    assert(store_commit);

#if GEM5_ENABLE_MATRIX
    amu_ctrl = (int (*)(void *))dlsym(handle, "difftest_amu_ctrl");
    amu_exec = (int (*)(void *, void *))dlsym(handle, "difftest_amu_exec");
    get_mreg_row_addr = reinterpret_cast<decltype(get_mreg_row_addr)>(
        dlsym(handle, "get_mreg_row_addr"));
    amu_lazy = (void (*)(void *, void *, void *, void *, void *))dlsym(
        handle, "difftest_amu_lazy");
    msync_event = (int (*)(void *))dlsym(handle, "difftest_msync_event");
    matrix_store_commit =
        (int (*)(uint64_t *, uint64_t *, uint32_t *, uint32_t *, uint32_t *,
                 bool *))dlsym(handle, "difftest_matrix_store_commit");
#endif // GEM5_ENABLE_MATRIX

    raise_intr = (void (*)(uint64_t))dlsym(handle, "difftest_raise_intr");
    assert(raise_intr);
    // Optional: older NEMU references and Spike do not expose this API.
    interrupt_delegate = (void (*)(void *))dlsym(
        handle, "difftest_interrupt_delegate");

    isa_reg_display = (void (*)(void))dlsym(handle, "isa_reg_display");
    assert(isa_reg_display);

    query = (void (*)(void *, uint64_t))dlsym(handle, "difftest_query_ref");
#ifdef ENABLE_RUNHEAD
    assert(query);
#endif

    multiCore = multi_core;
    if (multiCore) {
        nemuSetHartId = (void (*)(int))dlsym(handle, "difftest_set_mhartid");
        assert(nemuSetHartId);
        nemuPutGmaddr = (void (*)(uint8_t *))dlsym(handle, "difftest_put_gmaddr");
        assert(nemuPutGmaddr);
    }

    if (enable_sdcard_diff) {
        sdcard_init = (void (*)(const char *, const char *))dlsym(
            handle, "difftest_sdcard_init");
        assert(sdcard_init);
    }

    skipPerfCntCsr();

    auto nemu_init = (void (*)(void))dlsym(handle, "difftest_init");
    assert(nemu_init);

    nemu_init();
#if GEM5_ENABLE_MATRIX
    // Inspect REF-owned geometry before the first DUT_TO_REF register copy
    // can overwrite CSR shadows. Lazy exports full physical registers.
    riscv64_CPU_regfile initial = {};
    regcpy(&initial, REF_TO_DUT);
    fatal_if(initial.tlenb != 8192 || initial.trlenb != 64 ||
             initial.alenb != 65536 || initial.msync != 32,
             "Incompatible Matrix reference geometry before state sync: "
             "TLENB=%llu TRLENB=%llu ALENB=%llu MSYNC=%llu", initial.tlenb,
             initial.trlenb, initial.alenb, initial.msync);
#endif
    fatal_if(!enable_mem_dedup && refGetPmem && !refGetPmem(),
             "NEMU REF requires external memory; enable memory deduplication "
             "or select a non-dedup REF");
}

void
RefProxy::attachBackedMemory(void *memory, size_t size)
{
    fatal_if(!ref_get_backed_memory || !refGetPmem,
             "REF does not support verified memory attachment");
    ref_get_backed_memory(memory, size);
    fatal_if(refGetPmem() != memory,
             "NEMU REF did not attach GEM5 backing memory; rebuild the REF "
             "with CONFIG_ENABLE_MEM_DEDUP=y and CONFIG_USE_MMAP=n");
}

void
NemuProxy::initState(int coreid, uint8_t *golden_mem)
{
    if (multiCore) {
        warn("Setting mhartid to %d\n", coreid);
        setHartId(coreid);
        warn("Setting gmaddr to %#lx\n", (uint64_t) golden_mem);
        nemuPutGmaddr(golden_mem);
    }
}

void
NemuProxy::setHartId(int coreid)
{
    if (multiCore) {
        nemuSetHartId(coreid);
    }
}


SpikeProxy::SpikeProxy(int coreid, const char *ref_so, bool enable_sdcard_diff)
{
    handle = openDiffTestHandle(ref_so);
    printf("Using %s for difftest\n", ref_so);
    if (!handle) {
        printf("%s\n", dlerror());
        assert(0);
    }

    this->memcpy = (void (*)(paddr_t, void *, size_t, bool))dlsym(
        handle, "difftest_memcpy");
    assert(this->memcpy);

    this->memcpy_init = (void (*)(paddr_t, void *, size_t, bool))dlsym(
        handle, "difftest_memcpy_init");
    if (this->memcpy_init == nullptr) {
        warn("difftest_memcpy_init not found, using difftest_memcpy instead");
        this->memcpy_init = this->memcpy;
    }
    assert(this->memcpy_init);

    regcpy = (void (*)(void *, bool))dlsym(handle, "difftest_regcpy");
    assert(regcpy);

    csrcpy = (void (*)(void *, bool))dlsym(handle, "difftest_csrcpy");
    assert(csrcpy);

    uarchstatus_cpy =
        (void (*)(void *, bool))dlsym(handle, "difftest_uarchstatus_sync");
    assert(uarchstatus_cpy);

    exec = (void (*)(uint64_t))dlsym(handle, "difftest_exec");
    assert(exec);

    guided_exec = (vaddr_t(*)(void *))dlsym(handle, "difftest_guided_exec");
    assert(guided_exec);

    update_config = (vaddr_t(*)(void *))dlsym(handle, "update_dynamic_config");
    assert(update_config);

    store_commit = (int (*)(uint64_t *, uint64_t *, uint8_t *))dlsym(
        handle, "difftest_store_commit");
    assert(store_commit);

    raise_intr = (void (*)(uint64_t))dlsym(handle, "difftest_raise_intr");
    assert(raise_intr);

    isa_reg_display = (void (*)(void))dlsym(handle, "isa_reg_display");
    assert(isa_reg_display);

    if (coreid > 0) {
        panic("Multi-core difftest on spike is not supported or not tested\n");
    }

    assert(!enable_sdcard_diff);

    skipPerfCntCsr();

    auto nemu_init = (void (*)(void))dlsym(handle, "difftest_init");
    assert(nemu_init);

    nemu_init();
}
