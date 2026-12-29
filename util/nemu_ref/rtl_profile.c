/* Keep the embedded pairing guard and release NEMU's private RAM on dlclose. */
#include <isa.h>
#include <memory/paddr.h>
#include <stddef.h>
#include <sys/mman.h>

#if defined(CONFIG_DIFFTEST_REF_FOR_GEM5) || defined(CONFIG_LIGHTQS) || \
    !defined(CONFIG_USE_MMAP) || defined(CONFIG_ENABLE_MEM_DEDUP) || \
    !defined(CONFIG_RV_SV48) || !defined(CONFIG_RV_SMSTATEEN) || \
    !defined(CONFIG_DIFFTEST_STORE_COMMIT) || defined(CONFIG_DIFFTEST_STORE_COMMIT_AMO)
#error "Incompatible embedded reference configuration"
#endif

_Static_assert(offsetof(riscv64_CPU_state, difftest_state_end) == 1376 &&
               offsetof(riscv64_CPU_state, v) == 664 &&
               offsetof(riscv64_CPU_state, vr) == 800 &&
               offsetof(riscv64_CPU_state, vstart) == 1312 &&
               offsetof(riscv64_CPU_state, fcsr) == 1368, "RV64GCVH layout");
const unsigned RTL_DIFFTEST_REF_PROFILE = 0x48565631u;

void difftest_close(void) {
  uint8_t *memory = get_pmem();
  if (memory && memory != MAP_FAILED)
    munmap(memory, MEMORY_SIZE);
  set_pmem(true, NULL);
}
