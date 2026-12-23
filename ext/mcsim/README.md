# MCSim for Classic memory

The [OpenXiangShan MCSim](https://github.com/OpenXiangShan/MCSim) submodule
pins the library source. Initialize it explicitly from the GEM5 root:

```sh
git submodule update --init ext/mcsim/MCSim
git -C ext/mcsim/MCSim rev-parse HEAD
make -C ext/mcsim/MCSim verilator-lib
scons build/RISCV/gem5.opt MCSIM_DIR=ext/mcsim/MCSim
build/RISCV/gem5.opt configs/example/kmhv3.py \
    --mem-type=MCSim --mem-channels=1 --generic-rv-cpt=/path/to/checkpoint.zstd
```

Omitting `MCSIM_DIR` builds GEM5 without MCSim, even if the submodule is
initialized. You may also set `MCSIM_DIR` to an external checkout that
supplies `include/mcsim_c_api.h` and `build-verilator-lib/libmcsim.a`.
An external checkout may use different model settings; record its revision
when comparing results.

For a paired [XiangShan](https://github.com/OpenXiangShan/XiangShan/pull/6807)
build, use the same checkout as `MCSIM_HOME` with `WITH_MCSIM=1` and set
`MCSIM_CPU_FREQ_MHZ` to the GEM5 `cpu_freq_mhz` value (3000 by default).
The pinned model's `include/config.h` sets the 800 MHz controller clock, DDR
timings and two internal channels; physical address bit 6 selects the channel.
The model's `src/AddrMap/AddrMap.cc` defines the per-channel mapping and two
ranks. GEM5's `--mem-channels=1` selects one Classic memory object; the model
performs channel interleaving internally. Use 64-byte cache lines and one
contiguous memory range below 32 GiB. Checkpoints preserve GEM5 RAM contents,
but do not restore the internal timing state of MCSim.

For performance results, record the submodule revision, library hash, CPU
frequency, checkpoint and measurement window. DRAMsim3 uses a separate timing
and address mapping configuration; the two backends can differ even when
channel count and workload match.
