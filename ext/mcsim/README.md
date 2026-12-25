# 在 GEM5 Classic 内存中使用 MCSim

[MCSim](https://github.com/OpenXiangShan/MCSim) 是一个内存时序模型：它决定一笔请求
什么时候能接收、什么时候完成。原来 XS-GEM5 默认在 Classic 内存总线后面接 DRAMsim3；
现在也可以选择 MCSim，并复用香山 RTL 使用的 C API。默认仍是 DRAMsim3。

## 一笔内存请求怎么走

```text
CPU / cache → Classic 内存总线 → GEM5 的 MCSim 适配器
                                     ├─ MCSim：接收事务、计算完成时间
                                     └─ GEM5 RAM：保存和读写实际数据
```

1. **GEM5 接包。** [适配器](../../src/mem/mcsim/mcsim.cc) 保留原始请求包
   (`Packet`)，包括地址、大小、数据和写掩码。按总线延迟等到可以发出时，再把请求交给模型。
2. **MCSim 计算时序。** GEM5 每个模型前端周期推进一次 MCSim。提交时只传
   **64 B 行基址、读写方向和事务 ID**；如果原请求跨行，就依次提交各行，模型暂时收不下就稍后再试。
3. **GEM5 读写数据、按需回包。** 读要等所有行完成，才从 GEM5 RAM 取出原请求需要的字节。
   写在最后一行被模型接收时就更新 GEM5 RAM，需要应答的写可以先回包；适配器仍要按 ID
   收到最后的写完成，才把这笔请求移出在途队列。

例如，读 `0x103c` 开始的 8 个字节会跨两条 64 B 行。MCSim 看到的是 `0x1000`
和 `0x1040` 两笔事务；上游最后只收到一个包含原来 8 个字节的读响应。

请求重试和响应背压仍由 GEM5 的端口处理。保存 checkpoint 前，GEM5 会等待模型在途事务
和待发响应排空。checkpoint 保存的是 GEM5 RAM 数据，恢复后不会延续 MCSim 库内的时序状态。

## 编译和运行

在 GEM5 仓库根目录执行：

```sh
git submodule update --init ext/mcsim/MCSim
git -C ext/mcsim/MCSim rev-parse HEAD
make -C ext/mcsim/MCSim verilator-lib
scons build/RISCV/gem5.opt MCSIM_DIR=ext/mcsim/MCSim
```

本 PR 固定到经过 GEM5 构建和测试的 MCSim commit：

```text
b26b9bbb4e1b80e773432ac84d048ca955ec028f
```

版本关系是：MCSim 项目版本 `2e6d30b6cfcb3ea77e069ae2dbeccaa915c419e4`
→ 地址映射更新 `838e8183649a2dc880a13907f3e4d519948630de`
→ 本 PR 的空队列保护 `b26b9bbb4e1b80e773432ac84d048ca955ec028f`。
因此本 PR 保留 `b26b9bbb`：它包含项目版本之后的地址映射提交，并额外修复了空读写队列访问。
运行上面的 `git submodule update` 后，可用 `git -C ext/mcsim/MCSim rev-parse HEAD`
确认检出的精确版本。

XiangShan 源码树也通过 YuQuan 子模块记录了一个 MCSim gitlink；此外，RTL 构建支持用
`MCSIM_HOME` 指向外部副本。当前记录的 XiangShan → YuQuan → MCSim 提交链为
`54f29110` → `82ae34ec` → `99bd60f3`。已有 RTL 性能归档的构建日志则记录实际使用
外部目录 `vendor/MCSim`，其 SHA 是 `838e8183`，不是本 PR 的 `b26b9bbb`。
因此源码 gitlink 与某次 RTL 构建实际使用的版本要分别核实；严格比较两端性能时，
应让 RTL 和 GEM5 使用同一个精确 commit，并在日志中记录 `MCSIM_HOME` 对应的 SHA。
`verilator-lib` 是 MCSim 的库构建目标，这一步不需要编译香山 RTL。
只有编译 GEM5 时传入 `MCSIM_DIR`，才会把 MCSim 编进去。也可以指向外部 MCSim 目录，
该目录需要有 `include/mcsim_c_api.h` 和 `build-verilator-lib/libmcsim.a`。

运行时再选择 MCSim，例如用 `kmhv3.py` 跑 checkpoint：

```sh
build/RISCV/gem5.opt configs/example/kmhv3.py \
    --mem-type=MCSim --mem-channels=1 --generic-rv-cpt=/path/to/checkpoint.zstd
```

`--mem-channels=1` 表示 GEM5 只在 Classic 总线上挂**一个内存对象**。固定版本的 MCSim
内部仍有两个通道，由物理地址 bit 6 选通道。使用时要求 64 B cache line 和一个连续的
RAM 地址区间，区间首尾按 64 B 对齐，实际物理地址低于 32 GiB。RAM 端口不支持直接收到
timing 模式的 AMO 或 LL/SC 请求。MCSim 配置要求系统带 cache hierarchy；没有 cache 的配置会在
启动时被拒绝，因为 LL/SC 必须由上游 cache 处理。

## 和香山 RTL 做对照

香山主仓库通过 `MCSIM_HOME` 指定模型目录。`xs-env` 的 `env.sh` 默认把它指向
`xs-env` 的 MCSim 子模块。RTL 侧用 `WITH_MCSIM=1`；做配对实验时，建议让 RTL 的
`MCSIM_HOME` 和 GEM5 的 `MCSIM_DIR` 指向同一个已构建的目录。
RTL 的 `MCSIM_CPU_FREQ_MHZ` 要与 GEM5 的 [`cpu_freq_mhz`](../../src/mem/mcsim/MCSim.py)
一致，默认都是 3000 MHz。GEM5 的这个参数不会自动跟随 `--cpu-clock`。模型内部的
800 MHz 控制器时钟和 DDR 时序由 MCSim 的 `include/config.h` 配置；地址映射由
`src/AddrMap/AddrMap.cc` 定义。

记录模型版本、库哈希、时钟、checkpoint 和测量窗口，方便复现。同一版 MCSim 可以让两边
使用相同的内存控制器模型，但 GEM5 和 RTL 的 cache、预取和总线仍可能送出不同的请求流，
所以 IPC 不一定相同。DRAMsim3 还使用独立的 DDR 时序和地址映射配置。

这个版本仍有已知的空队列访问问题：只收到读或写请求时，MCSim 可能访问另一侧空队列的队首，
开启 `_GLIBCXX_ASSERTIONS` 的库可能因此中止仿真。修复应在 MCSim 合入后，由 RTL 和 GEM5
同步更新版本。

`diagnostic/DRAMsim3-MCSim-primary-aligned.ini` 是性能归因用的 DRAMsim3 对照配置，匹配
当前 MCSim 的 2 channel、地址字段顺序（rank 在 row 上方），并近似匹配 tCK/CL/tRCD/tRP 等主要时序。可用
`--dramsim3-ini=ext/mcsim/diagnostic/DRAMsim3-MCSim-primary-aligned.ini` 运行。它用于区分
主要配置差异的影响，不会改变 DRAMsim3 默认值；MCSim 与 DRAMsim3 的刷新实现、控制器调度
和读返回流水线仍不同，因此这不是两个模型的完全等价配置。
