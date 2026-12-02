# KMHV3 单核关预取时的 Classic / Ruby CHI 对齐

单核 KMHV3 关闭预取，SPEC CPU2006 INT 采用 **20M 条指令预热 + 20M 条指令测量**。校准后，一套 CHI 配置在 **12/12 个程序**上相对 Classic 的加权 IPC 差落在 ±5% 内，几何平均 **+0.57%**。89 个切片中有 83 个在 ±5% 内。以下参考是同版本的 Classic；评估某项优化能给 RTL 省几拍，还需要对照 RTL 对应事件。

## 标准窗口的 89 个整数切片

在本地从相同检查点运行四组配置，共 356 次。均使用 `13c0ccef38` 构建的同一 opt 二进制（SHA-256 `270089ea97308f6f83b1a6881c2713804d299eb463f3490cccd6431d1a8430a9`）、3 GHz 单核 KMHV3、Hybrid ROB、内置 DDR4_2400_8x8 和同一 NEMU REF。四组都启用 Difftest，关闭 TEA、DIP、各级缓存预取及三个页表 walker 的 next-line。清单为 GCC16 RVA23 no-vector 的 `checkpoints_cov0.3.json`。12 个程序共 35 个输入，各自取清单中的全部点。

四组均正常运行至指令数上限。逐点从预热后的统计段提取实际指令数与周期，同一批切片在各组的测量段均为 19,999,983 至 20,000,016 条。用 `gem5_data_proc/simpoint_cpt/compute_weighted.py` 按各输入的归一化 SimPoint 权重合并 CPI，再按输入的全程指令数合并到程序级。下表的百分比是同程序 CHI IPC 相对 Classic 的变化，正数表示 CHI 模拟的 CPU 更快。最后一行是 12 个程序 IPC 比值的几何平均。[逐点权重、指令数、周期与主机耗时](ruby-chi-kmhv3-spec06-20m.csv)

| 程序 | 点数 | Classic IPC | 原 CHI Crossbar | 仅换私有路由 | 校准后 IPC | 校准后相对 Classic |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| astar | 4 | 3.302 | −8.36% | −3.72% | 3.277 | −0.77% |
| bzip2 | 12 | 2.587 | −2.92% | −0.57% | 2.602 | +0.56% |
| gcc | 20 | 2.798 | −11.99% | −6.02% | 2.741 | −2.03% |
| gobmk | 15 | 2.169 | −2.22% | −0.04% | 2.184 | +0.69% |
| h264ref | 12 | 5.411 | −1.78% | −0.22% | 5.432 | +0.39% |
| hmmer | 3 | 6.706 | −3.64% | −0.81% | 6.696 | −0.14% |
| libquantum | 3 | 3.895 | −13.50% | −6.61% | 4.052 | +4.04% |
| mcf | 2 | 0.517 | −14.90% | −6.71% | 0.529 | +2.43% |
| omnetpp | 1 | 1.322 | −12.15% | −6.06% | 1.362 | +3.01% |
| perlbench | 4 | 4.775 | −2.88% | −0.67% | 4.781 | +0.13% |
| sjeng | 3 | 2.892 | −0.17% | +0.51% | 2.920 | +0.97% |
| xalancbmk | 10 | 3.601 | −21.54% | −12.03% | 3.519 | −2.28% |
| **INT 几何平均** | **89** | — | **−8.24%** | **−3.65%** | — | **+0.57%** |
| **±5% 内的程序数** | | | **6/12** | **7/12** | | **12/12** |

### 一个 L2 命中为什么会快起来

L1 缺失、L2 命中时，O3 中等待这次 load 的指令要等请求抵达 L2、数据返回、CPU 唤醒。原 CHI Crossbar 给 L1 和同核 L2 各接了一条通往中央路由器的路径。把 L1I、L1D 和私有 L2 接到同一个 RNF 路由器，就可以在核内转发。此时单核 L2 到 LLC、LLC 到内存仍各经过两条内部链路；共享链路上的竞争会随拓扑变化。[私有拓扑](../../../configs/example/noc_config/kmhv3_private.py)

在这个拓扑上，把 L2 tag 从 2 拍降到 1 拍、LLC data 从 17 拍降到 5 拍，与 Classic KMHV3 的阵列参数对应。SimpleNetwork 在私有路由器把消息送到控制器的外部输出端再少算 1 拍，链路仍为 1 拍。这影响发往该核控制器的各类流量，包括 LLC 回包和 snoop。所有程序共用相同参数。CHI 的响应、数据和 snoop 继续按原协议接收。[阵列配置](../../../configs/ruby/CHI.py) · [路由器配置](../../../configs/topologies/CustomMesh.py)

| 每个后继依赖 load 的模拟周期 | Classic | 原 CHI Crossbar | 仅换私有路由 | 校准后 |
| --- | ---: | ---: | ---: | ---: |
| 256 KiB 指针链，全部 L2 命中 | 10.00 | 24.00 | 16.00 | 13.00 |
| 4 MiB 地址跨度，混合 L2 和 LLC 命中 | 21.94 | 41.64 | 33.64 | 23.25 |
| 冷读指针链，每一步访问 DRAM | 251.68 | 249.13 | — | 236.48 |

前两行取同一环的第三遍与第二遍周期差，除以 4,096。4 MiB 测试用 `SLOT_BYTES=1024`，校准后的 CHI 实测增量包含 1,765 次 L2 命中、2,331 次 LLC 命中和 0 次 DRAM 读。冷读测试取首次遍历两个不同半环与只遍历第一个半环的差，每个后端恰好多出 4,096 次内存读。它显示校准后近端 L2 命中仍多 3 拍，而冷 DRAM 访问已比 Classic 快 6.04%。[热链源码](../../../tests/test-progs/riscv-chi-stream/l2-latency.S) · [冷链源码](../../../tests/test-progs/riscv-chi-stream/cold-latency.S)

### 仍值得单独看的切片

- `xalancbmk/6663` 由 −42.40% 收窄到 **−17.04%**，这个点贡献了 xalancbmk 最终加权 CPI 增量的约 80%。Classic / 校准后同一测量段中分别有 423,998 / 423,817 次 L2 demand hit，内存读请求仅 329 / 905 次。平均 load 从首次发射到完成的时间是 4.20 / 4.90 拍。在 8 个选点的额外实验里，去掉 L1 请求和 L2 数据发送各一拍后，这个切片变为 −10.32%，支持近端命中返回时序仍然偏慢的判断。
- 同一额外实验使 `mcf/12886` 从 **+5.34%** 扩大到 **+6.83%**，冷指针链进一步降到 233.93 拍。当前配置保留这两处发送延迟。其余超出 ±5% 的切片是 `gcc_g23/50` −9.29%、`gcc_s04/7954` −6.64%、`bzip2_liberty/4539` −5.01%、`libquantum/86704` +9.79%。最后这个点的 Classic / CHI 内存读请求为 31,053 / 24,512，单一延迟参数无法解释流量差异。

### 小程序、正确性与主机耗时

CoreMark 的两个后端均通过 Difftest，退休 3,151,499 条指令，Classic 用 1,369,977 拍，校准后的 CHI 用 1,306,981 拍（IPC **+4.82%**）。nexus-am 的 `load-store`、`bubble-sort`、`mul-longlong` 均通过，两边各自退休指令数相同，IPC 差分别为 +6.08%、+2.88%、+5.75%。这些程序包含冷启动。相同时序和网络配置另跑了 2 核、4 核 Ruby MemTest，使用小缓存制造替换、20% functional access、seed 5489。两次均在首个 tester 达到 10,000 次读后正常退出。多核 O3 性能、开启预取后的性能及 RTL 逐拍对照尚未评估。

在 89 个标准窗口逐点比较测量段的 `hostSeconds`，校准后 CHI / Classic 中位数为 **1.15×**，原 Crossbar 为 1.32×。这些是共享主机多批并发运行的观测，校准组和 Classic 组使用了不同的逻辑核，主机负载会影响耗时。另外固定在同一逻辑核，按 Classic、CHI、CHI、Classic 顺序跑完 CoreMark。四次模拟段主机耗时依次为 48.24、59.31、58.03、46.60 秒，两个 CHI 的均值为两个 Classic 均值的 **1.24×**。

### 复现标准窗口

从仓库根目录运行，`PROFILE` 指向 `spec06_gcc16_rva23_novec_260820`，`GCBV_REF_SO` 使用 `af9d4ce51fc2-gem5-r4-multi16g-zfa-cbo-sstc/normal/riscv64-nemu-interpreter-so`。校准后的时序配置在 `b37f713e1e`。原始 89 点试验通过参数覆盖设置同样的数值。逐一对照最终入口生成的 `config.ini` 与这 89 份配置，差异仅为检查点文件及输出目录路径。

```bash
scons build/RISCV_CHI/gem5.opt --gold-linker -j16
point=( "${PROFILE}"/checkpoint/xalancbmk/13770/*_memory_.zstd )
common=(configs/example/kmhv3.py "--generic-rv-cpt=${point[0]}"
  --no-pf --disable-tea --disable-dip --mem-type=DDR4_2400_8x8
  --warmup-insts-no-switch=20000000 --maxinsts=40000000)
for tlb in itb dtb l2_shared; do
  common+=(-P "system.cpu[0].mmu.${tlb}.walker.open_nextline=False")
done
build/RISCV_CHI/gem5.opt -d m5out/classic-20m "${common[@]}"
build/RISCV_CHI/gem5.opt -d m5out/chi-20m "${common[@]}" --ruby --network=simple \
  --ruby-clock=3GHz --chi-l2-adapter=issue --chi-kmhv3-timing --chi-l1d-refill-hint \
  --topology=CustomMesh --chi-config=configs/example/noc_config/kmhv3_private.py
```

要在同一提交重放上表两组中间结果，原 Crossbar 组省去最后一行的拓扑参数，把 L2 tag 和 LLC data 恢复到 2 和 17 拍。仅换私有路由组保留拓扑，同时把这两个阵列参数及私有路由器输出恢复到 2、17、1 拍。也可直接用 `7ec85c9cb2` 复跑原 Crossbar，用 `523dbb4418` 复跑仅换拓扑的组。

## 历史对照（短窗口与原 CHI Crossbar）

在 SPEC06 0.3c 的全部 89 个整数检查点上，预热 200 万、测量 300 万条指令时，CHI 的加权 IPC 几何平均比 Classic 低 **3.84%**。12 个程序中有 9 个落在 ±5% 以内，最大的三个偏差出现在 mcf、xalancbmk 和 gcc。以下数据使用提交 `13c0ccef38` 的同一个 `RISCV_CHI/gem5.opt` 运行两个后端，后续提交 `dde103f44e` 加入了整行写测试的源码。Classic 提供当前 KMHV3 模型的参照，文中的周期均为模拟值。

### 较短窗口的 SPEC CPU2006 INT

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

### 为什么 GCC 有一个点会差 37%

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

### mcf 和 xalancbmk 的慢点

在 2M+3M 窗口，`mcf/6753` 的 IPC 低 24.85%。Classic 和 CHI 的内存控制器分别收到 59,584 和 59,591 次读。两边完成相同的 3,000,000 条指令，CHI 多用 1,589,450 拍。这一差距在内存读流量近乎相同时仍然存在。`xalancbmk/6663` 的差距为 −42.29%，CHI 的 64,279 次 L2 demand 访问中有 63,476 次命中。下表保持指令窗口和其他参数一致，每次只更改 CHI 的一个参数。

| 2M+3M 单点 IPC 差 | CHI 基线 | 仅 Crossbar 换 Pt2Pt | 仅 LLC 数据阵列 17 拍降到 8 拍 |
| --- | ---: | ---: | ---: |
| `mcf/6753` | −24.85% | −17.90% | −20.86% |
| `xalancbmk/6663` | −42.29% | −35.00% | −42.29% |

Pt2Pt 使两个点的 IPC 都更接近 Classic。降低末级缓存数据阵列延迟只改善了 mcf，符合 xalancbmk 的大部分请求已经在私有 L2 命中的观察。网络拓扑同时影响多个层级，因此这组对照还不能把少掉的周期全部归到 L1–L2。

### 小程序和 L2 命中路径

CoreMark 两边均正常退出并退休 3,151,499 条指令，Classic 为 1,369,977 周期，CHI 为 1,303,913 周期（IPC +5.07%）。nexus-am 的 `load-store`、`bubble-sort`、`mul-longlong` 均通过 Difftest，两边退休指令数逐项相同，IPC 差分别为 +1.14%、+1.02%、+1.08%。这些短程序包含冷启动。

用 256 KiB 的指针链看单次 L2 命中。第二次和第三次遍历同一环，每次新增 4,096 个相互依赖的 load。取两次运行的周期差除以 4,096，得到包含请求、回包和 O3 唤醒在内的每步间隔。Classic 为 10 拍，CHI Crossbar 为 24 拍。仅换成 SimpleNetwork 自带的 Pt2Pt，CHI 为 20 拍。Pt2Pt 同时缩短了其他层的路径，在 `bzip2_combined/5764` 短窗口中反而使 IPC 偏差从 +11.79% 变为 +12.39%。当前保留 Crossbar 作为比较基线。需要评估私有 L2 优化能省几拍时，优先单独校准核内 L1–L2 的往返路径，并用 RTL 对应事件确认。

### 在历史提交复现 2M+3M 的一个点

在 `7ec85c9cb2` 的仓库根目录运行，`PROFILE` 指向 `spec06_gcc16_rva23_novec_260820`，`GCBV_REF_SO` 指向配套的 normal REF（此次为 `af9d4ce51fc2-gem5-r4-multi16g-zfa-cbo-sstc`）。输出目录可自行替换。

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
