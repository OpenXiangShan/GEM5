# KMHV3 单核关预取时的 Classic / Ruby CHI 对齐

在 SPEC06 0.3c 的全部 89 个整数检查点上，预热 200 万、测量 300 万条指令时，CHI 的加权 IPC 几何平均比 Classic 低 **3.84%**。12 个程序中有 9 个落在 ±5% 以内，最大的三个偏差出现在 mcf、xalancbmk 和 gcc。以下数据使用提交 `13c0ccef38` 的同一个 `RISCV_CHI/gem5.opt` 运行两个后端，后续提交 `dde103f44e` 加入了整行写测试的源码。Classic 提供当前 KMHV3 模型的参照，文中的周期均为模拟值。

## SPEC CPU2006 INT

两边均使用单核 `kmhv3.py`、3 GHz、Hybrid ROB、DDR4_2400_8x8 和相同的 NEMU REF，开启 Difftest。各级缓存关闭硬件预取，三个页表 walker 关闭 next-line。两边 L1I/D 各 64 KiB、私有 L2 为 2 MiB、L3 为 32 MiB。L2 都用 XS-DRRIP，Classic L3 用 LRU，CHI L3 用 Tree-PLRU。CHI 用 SimpleNetwork 的 Crossbar，打开 L2 请求发射建模、KMHV3 时序参数和 L1D 提前唤醒。

取 CI 配置 `spec06-rva23-novec-gcc16-0.3c` 的 12 个整数程序、89 个检查点。每档窗口的两个后端都从同一份 GCPT 启动，从预热后的最后一段统计取实际指令数和周期。对每个输入按 0.3c 的 SimPoint 权重归一化 CPI，再按各输入的全程指令数合并。表中 IPC 为加权 CPI 的倒数。最后一行是 12 个程序 IPC 比值的几何平均。正数表示 CHI 的模拟 CPU 更快。可用随附的原始计数复算。[逐点指令数、周期与权重](ruby-chi-kmhv3-spec06.csv)

| 程序 | 点数 | IPC 差，预热 20 万 / 测量 30 万 | Classic IPC，预热 200 万 / 测量 300 万 | CHI IPC，同一窗口 | IPC 差，同一窗口 |
| --- | ---: | ---: | ---: | ---: | ---: |
| astar | 4 | −1.58% | 1.965 | 1.913 | −2.61% |
| bzip2 | 12 | +1.40% | 2.058 | 2.032 | −1.25% |
| gcc | 20 | −10.85% | 1.913 | 1.813 | −5.25% |
| gobmk | 15 | −0.70% | 1.975 | 1.937 | −1.97% |
| h264ref | 12 | −0.32% | 5.700 | 5.696 | −0.06% |
| hmmer | 3 | −0.85% | 6.134 | 5.927 | −3.37% |
| libquantum | 3 | +0.83% | 0.957 | 0.964 | +0.82% |
| mcf | 2 | −2.38% | 0.524 | 0.444 | −15.20% |
| omnetpp | 1 | −0.14% | 0.623 | 0.608 | −2.45% |
| perlbench | 4 | −0.63% | 5.046 | 4.921 | −2.46% |
| sjeng | 3 | +0.19% | 2.604 | 2.602 | −0.06% |
| xalancbmk | 10 | −0.31% | 1.942 | 1.731 | −10.86% |
| **INT 几何平均** | **89** | **−1.33%** | — | — | **−3.84%** |

两档窗口覆盖同一批 89 个点。延长窗口同时改变了预热程度和被测的程序阶段。额外抽查的两个点采用 CI 长度，预热和测量各 2000 万条指令。`gcc_s04/3001` 的 IPC 差为 −0.43%（Classic 2.457，CHI 2.447），`xalancbmk/13770` 的 IPC 差为 −3.42%（Classic 4.597，CHI 4.440）。

逐点用最后一个统计段的 `hostSeconds` 相除，CHI / Classic 的中位数在短窗口为 1.31 倍，在长窗口为 1.32 倍。两边使用同一主机。长窗口所有配对都先后绑定到相同的逻辑核。短窗口有一组 h264ref 复跑时使用了不同的逻辑核。这个比值衡量带 Difftest 的模拟吞吐开销，排除了检查点装载和预热。

## 为什么 GCC 有一个点会差 37%

`gcc_s04/3001` 的 30 万条短窗口里，Classic 发出 28,349 次 L1D 整行写请求，内存控制器收到 696 次读请求。CHI 的 L1D 发出 28,523 次 ReadUnique，内存控制器收到 8,644 次读请求。整行都会被覆盖时，Classic 可以只拿独占写权限。CHI 在本次启用的 L1 写分配路径上，还会把旧数据取来。本地上游 gem5 快照 `5d105c6ee9` 的 `Initiate_StoreMiss` 在分配时也发 `SendReadUnique`。香山 RTL 的 `MissQueue.scala` 在 `full_overwrite` 时选择 `acquirePerm`，普通缺失选择 `acquireBlock`。 [香山 RTL](https://github.com/OpenXiangShan/XiangShan/blob/0a43375a7df2b73f942d6a2de30d8c09d4fb297e/src/main/scala/xiangshan/cache/dcache/mainpipe/MissQueue.scala#L991) · [上游 gem5](https://github.com/gem5/gem5/blob/5d105c6ee92ac035ccc55cc8fd40c1aafc632440/src/mem/ruby/protocol/chi/CHI-cache-actions.sm#L1180)

| 同一 GCC 短窗口 | IPC | 内存控制器读请求 |
| --- | ---: | ---: |
| Classic | 1.606 | 696 |
| Classic 只关闭 L1D 整行写优化 | 0.943 | 8,551 |
| CHI | 1.005 | 8,644 |

在 Classic 上仅改 `system.cpu[0].dcache.do_fast_writeline=False`，读请求增至 8,551 次，IPC 从 1.606 降到 0.943。对照点 `mcf/12886` 的 Classic 读请求在两种设置下都是 24,684。这个实验把整行写识别为该 GCC 窗口差距的主要来源。2M+3M 窗口中，同一个 GCC 点的差距缩到 −0.55%。同样是 2M+3M，`xalancbmk/13770` 的 Classic / CHI IPC 为 4.107 / 3.744（−8.85%）。只关闭 Classic 的整行写优化，IPC 变成 3.692，内存读请求从 1,471 增到 8,682，CHI 为 8,695。

为隔离写掩码的影响，裸机测试向 8,192 条冷缓存行逐行做八次 store，完整覆盖时写八个不同的字，部分覆盖时最后一次重复写第一个字。两个版本退休指令都是 90,122 条，退出前检查最后一行的已写字和末尾字。

| 写入模式 | Classic 周期 / 内存读请求 | CHI 周期 / 内存读请求 |
| --- | ---: | ---: |
| 覆盖整行 | 33,174 / 3 | 155,235 / 8,194 |
| 留下最后 8 字节 | 174,516 / 8,194 | 155,235 / 8,194 |

把 Classic 的整行写优化关闭，完整覆盖也变成 174,516 周期、8,194 次内存读。要在 CHI 上实现同类优化，仍要等目录确认独占权限，部分写要保留原字节，并验证有其他核持有脏副本时的 snoop 和 GoldenMem 更新顺序。调整固定的 L2 延迟无法消除这部分流量。

## mcf 和 xalancbmk 的慢点

在 2M+3M 窗口，`mcf/6753` 的 IPC 低 24.85%。Classic 和 CHI 的内存控制器分别收到 59,584 和 59,591 次读。两边完成相同的 3,000,000 条指令，CHI 多用 1,589,450 拍。这一差距在内存读流量近乎相同时仍然存在。`xalancbmk/6663` 的差距为 −42.29%，CHI 的 64,279 次 L2 demand 访问中有 63,476 次命中。下表保持指令窗口和其他参数一致，每次只更改 CHI 的一个参数。

| 2M+3M 单点 IPC 差 | CHI 基线 | 仅 Crossbar 换 Pt2Pt | 仅 LLC 数据阵列 17 拍降到 8 拍 |
| --- | ---: | ---: | ---: |
| `mcf/6753` | −24.85% | −17.90% | −20.86% |
| `xalancbmk/6663` | −42.29% | −35.00% | −42.29% |

Pt2Pt 使两个点的 IPC 都更接近 Classic。降低末级缓存数据阵列延迟只改善了 mcf，符合 xalancbmk 的大部分请求已经在私有 L2 命中的观察。网络拓扑同时影响多个层级，因此这组对照还不能把少掉的周期全部归到 L1–L2。

## 小程序和 L2 命中路径

CoreMark 两边均正常退出并退休 3,151,499 条指令，Classic 为 1,369,977 周期，CHI 为 1,303,913 周期（IPC +5.07%）。nexus-am 的 `load-store`、`bubble-sort`、`mul-longlong` 均通过 Difftest，两边退休指令数逐项相同，IPC 差分别为 +1.14%、+1.02%、+1.08%。这些短程序包含冷启动。

用 256 KiB 的指针链看单次 L2 命中。第二次和第三次遍历同一环，每次新增 4,096 个相互依赖的 load。取两次运行的周期差除以 4,096，得到包含请求、回包和 O3 唤醒在内的每步间隔。Classic 为 10 拍，CHI Crossbar 为 24 拍。仅换成 SimpleNetwork 自带的 Pt2Pt，CHI 为 20 拍。Pt2Pt 同时缩短了其他层的路径，在 `bzip2_combined/5764` 短窗口中反而使 IPC 偏差从 +11.79% 变为 +12.39%。当前保留 Crossbar 作为比较基线。需要评估私有 L2 优化能省几拍时，优先单独校准核内 L1–L2 的往返路径，并用 RTL 对应事件确认。

## 复现一个点

在仓库根目录运行，`PROFILE` 指向 `spec06_gcc16_rva23_novec_260820`，`GCBV_REF_SO` 指向配套的 normal REF（此次为 `af9d4ce51fc2-gem5-r4-multi16g-zfa-cbo-sstc`）。输出目录可自行替换。

```bash
scons build/RISCV_CHI/gem5.opt --gold-linker -j16
point=( "${PROFILE}"/checkpoint/gcc_s04/3001/*_memory_.zstd )
common=(configs/example/kmhv3.py "--generic-rv-cpt=${point[0]}"
  --no-pf --disable-tea --disable-dip --mem-type=DDR4_2400_8x8
  --warmup-insts-no-switch=2000000 --maxinsts=5000000)
for tlb in itb dtb l2_shared; do
  common+=(-P "system.cpu[0].mmu.${tlb}.walker.open_nextline=False")
done
build/RISCV_CHI/gem5.opt -d m5out/classic "${common[@]}"
build/RISCV_CHI/gem5.opt -d m5out/chi "${common[@]}" --ruby --network=simple \
  --ruby-clock=3GHz --chi-l2-adapter=issue --chi-kmhv3-timing --chi-l1d-refill-hint
```

整行写实验使用 [full-line-store.S](../../../tests/test-progs/riscv-chi-stream/full-line-store.S)，用 RISC-V GCC 链接 [link.ld](../../../tests/test-progs/riscv-smt-rar/link.ld)，分别编译默认版本和 `-DPARTIAL_LINE` 版本，`objcopy -O binary` 后用 `--raw-cpt` 跑到退出。指针链使用 [l2-latency.S](../../../tests/test-progs/riscv-chi-stream/l2-latency.S) 的 `-DNUM_PASSES=2` 和 `=3` 两个版本。源码中的对应入口是 Classic 的 `Cache::createMissPacket`、CHI 的 `Initiate_StoreMiss` 和 O3 唤醒的 `XSSequencer::observeRefill`。
