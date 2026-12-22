# 香山 Zicfiss 在 XS-GEM5 O3 中的实现

## 1. 版本与范围

- RTL 对照 [OpenXiangShan/XiangShan 的 zicfiss 分支](https://github.com/OpenXiangShan/XiangShan/commit/4c87286d5541c47bb5939e2f011232597a5bb1ca)，提交 `4c87286d5541c47bb5939e2f011232597a5bb1ca`，2026-12-18。本次对照副本位于 `build/xiangshan-zicfiss`。文中 RTL 路径相对 `src/main/scala/xiangshan`。
- 模型基于 XS-GEM5 `xs-dev` 的 `2e18878fb6`，目标配置为 RV64 全系统、单核单线程、普通二进制取指、`configs/example/kmhv3.py`、KMHV3Scheduler 和 Hybrid ROB。其他调度器需要提供 `SsCsr` 和 `SsCheck` 发射资源。
- RTL 的 `HasShadowStack` 默认关闭。GEM5 通过下列构建选项打开硬件能力及匹配的 NEMU 寄存器布局。运行中的指令使能仍由特权态和 SSE 决定。后续增量编译需要保留 `--enable-zicfiss`。

```sh
scons build/RISCV/gem5.opt --enable-zicfiss --gold-linker --ignore-style -j40
```

功能验证使用 NEMU 差分，尚未逐周期校准 RTL 时序。

## 2. 香山的执行路径

### 2.1 使能与译码

`backend/fu/NewCSR/NewCSR.scala:358,1748` 和 `CSRPermitModule.scala:66` 分别处理指令使能、SSAMOSWAP 和显式 SSP CSR 许可。令 M、H、S 分别表示 menvcfg、henvcfg、senvcfg 的 SSE 位，位置均为 bit 3。下表假定硬件支持 Zicfiss。

| 当前模式 | PUSH、POPCHK、RDP 生效条件 | 显式 SSP CSR 和 SSAMOSWAP 的特殊处理 |
|---|---|---|
| M | 恒关 | 允许显式访问 SSP。AMO 进入访存检查，常规 M/Bare 下报 Store access fault |
| HS | M | M 关闭报非法指令 |
| HU | M ∧ S | 任一关闭报非法指令 |
| VS | M ∧ H | M 关闭报非法指令，否则 H 关闭报虚拟指令 |
| VU | M ∧ H ∧ S | M 关闭报非法指令，否则 H 或 S 关闭报虚拟指令 |

SSP 是 `0x011` 的 URW CSR，复位为零，RV64 低三位只读零。上层 SSE 关闭时，下层受限位读零、写入保留原存储值。虚拟模式还受 H 层约束。详见 `Unprivileged.scala:129`、`HypervisorLevel.scala:83`、`SupervisorLevel.scala:71`。

`backend/vector/Decoder/DecodeChannel/PseudoDecodeChannel.scala` 使普通 MOP 优先，仅在已分配编码且使能时让出译码权。`ScalarMultiUopDecodeChannel.scala` 产生逐项操作数、立即数、提交类型和精确微操作数。关闭时 PUSH/POPCHK 无副作用，RDP 返回零。SSAMOSWAP 有独立许可判断。压缩形式由 `frontend/ifu/RvcExpander.scala` 处理。

| 指令 | 编码或匹配条件 |
|---|---|
| SSPUSH x1 / x5 | `0xce104073` / `0xce504073`，数据来自 rs2 |
| SSPOPCHK x1 / x5 | `0xcdc0c073` / `0xcdc2c073`，比较源来自 rs1 |
| SSRDP rd | `(inst & 0xfffff07f) == 0xcdc04073` 且 rd 非零，rd 为零保留 MOP |
| C.SSPUSH x1 / C.SSPOPCHK x5 | `0x6081` / `0x6281`，保留原始 2 字节长度 |
| SSAMOSWAP.W / .D | 掩码 `0xf800707f`，匹配 `0x4800202f` / `0x4800302f`，保留 aq/rl |

### 2.2 PUSH 和 POP 的八项拆分

对照 `backend/vector/Decoder/Uop/ScalaUopTable.scala` 的 `tableZicfiss` 以及 `DecodeFields/ScalarMultiUopDecodeChannel/ScalarNumWbField.scala`。P 和 T 对应 RTL 的 x32、x33。GEM5 的编号 32 已用于原有内部寄存器，因此在 `src/arch/riscv/regs/int.hh` 中顺延分配两个隐藏整数寄存器。架构 SSP 独立存放在 CSR 中。

| 序号 | SSPUSH | SSPOPCHK | O3 资源或约束 |
|---|---|---|---|
| 0 | P ← SSP | P ← SSP | SsCsr，ROB 授权后参与 ALU0 仲裁，不阻塞本组后续项 |
| 1 | [P−8] ← rs2 | T ← [P] | PUSH 走 STA 与 STD，共享 SQ。POP 走 LDU 和 LQ |
| 2 | SSPUSHCHK 检查 [P−8]，成功返回 −8 | SSCHECK 比较 T 和 rs1，匹配返回 8 | PUSH 走独立 LDU 和 LQ。POP 走 ALU0 上的 SsCheck。结果写 T |
| 3 | P ← P + T | P ← P + T | 常规整数 ADD |
| 4 | 暂存 SSP ← P | 暂存 SSP ← P | SsCsr，捕获 P 的新映射，允许提前执行，提交时生效 |
| 5 | P 映射到零 | 同左 | MoveFromZero，重命名消除 |
| 6 | T 映射到零 | 同左 | MoveFromZero，重命名消除 |
| 7 | 结束操作 | 同左 | 真正发射的整数操作。ROB 整组提交门控负责阻止年轻指令退休 |

PUSH 的第 1、2 项只共享旧 P，检查不依赖 rs2。检查经 SQ 转发时也必须返回步长。POP 读取完整 XLEN 后再比较。检查失败时写零步长，比较失配产生软件检查异常，cause 为 18，tval 为 3。访存失败优先于比较异常。RTL 在写回计数中排除两个消除项，PUSH 的 STA 和 STD 分开计算，故 PUSH 和 POP 分别有 7 和 6 次写回。GEM5 用 SQ 两半完成后的合并信号和 ROB 成员状态判断完成。

SSRDP 是一次受 ROB 授权的 SSP 读。SSAMOSWAP.W/D 复用原子交换路径，使用 rs1 地址和 rs2 数据，W 结果按 32 位符号扩展。保留 aq/rl 编码，沿用 O3 原子操作的队头授权、排空旧 Store 及后向序列化。单核下没有单独建模四种编码的跨核排序差异。

XiangShan 在末项添加 `BlockBack`。`backend/rob/Rob.scala` 在入队时置位 `hasBlockBackward`，ROB 清空后恢复入队。GEM5 在分派前已分配 ROB，因此用末项的 `SerializeAfter` 阻止后续分派。IEW 按线程记录发起序列化的动态序号，重试同一项时保留标记，首个更年轻的指令才获得 `SerializeBefore`。重定向撤销该序号时同时撤销标记。这样既能保证结束项可发射，也能让下一条指令等待本组退休。两者的 ROB 占用和恢复分派周期可能不同。

### 2.3 访问和翻译语义

核心依据是 `cache/mmu/MMUBundle.scala:843`、`TLB.scala:148–155,610–693`、`backend/fu/PMP.scala:406` 以及三条访存流水线。**指令使能和页类型解释必须分开计算**。S-stage 用 M，VS-stage 用 M ∧ H，只有 G-stage 时没有 SS 属性。S 位控制 U 模式能否执行 SS 指令，不参与上述页类型解释。

| 访问 | 数据路径 | 翻译与 A/D 条件 | 访存故障类别 |
|---|---|---|---|
| PUSH Store | STA + STD，共享 SQ | 写，A 和 D | Store/AMO |
| PUSH 检查 | LDU，LQ，结果为步长 | 写权限，A 和 D，检查完整 8 字节 | Store/AMO |
| POP 读 | LDU，LQ，结果为数据 | 读命令，要求 SS 页及 A，不要求 D | Store/AMO |
| SSAMOSWAP | 原子读改写，rs1 指定地址 | 原子写，A 和 D，按 W/D 定宽 | Store/AMO |

1. 先处理地址、页表访问错误、有效叶子、保留编码、超级页对齐及 U/SUM 权限。禁止把无效 PTE 或权限不足统一改判为 SS 页型错误。
2. 对可分类的 S/VS 叶子，XWR=010 且对应页解释开启时为 SS 页。允许普通 Load，普通 Store 和写型 AMO 报 7，取指报 1，已有 CBO.ZERO 走禁止写入路径。解释关闭时 010 仍为保留编码，报相应页故障。
3. SS 访问只读页 001 报 15，访问其他有效普通叶子报 7。Bare 或只有 G-stage 时缺少 S/VS 页属性，SS 访问报 7。适用的 A/D 检查在页型判断后执行。
4. 最终数据的 G-stage 需要 R 和 W，失败报 23。POP 在两级均不新增 D 要求。区分翻译 VS 页表页的隐式访问与最终数据访问，使用已有 VA、GPA 和异常委托路径。
5. POP 的 PMP 读检查额外要求写权限。PUSH 检查使用与真实 Store 一致的范围和写权限。PUSH/POP 拒绝 MMIO，未对齐走访问故障，不拆成两次访存。SSAMOSWAP 的未对齐检查沿用 AMO 的异常号 6。设备窗口由平台 PMA 的 UNCACHEABLE 和 STRICT_ORDER 标志识别。

### 2.4 两阶段翻译与陷入寄存器

一次 SS 访问可能先经过 G-stage 读取 VS 页表，再经过 G-stage 访问最终数据。`ssGuestLeafPermitted` 供 L2 命中和 PTW 共用，避免同一 PTE 在冷热路径得到不同结果。以下条件均要求有效、对齐且 U=1 的 G 叶子。

| G-stage 用途 | 权限与 A/D | 发生 Guest Page Fault 时的 GPA | mtinst 或 htinst |
|---|---|---|---|
| 隐式读取 VS 页表项 | R、A | VS 页表项本身的字节地址 | `0x3000` |
| 最终 POP 读取 | R、W、A | 栈槽地址，包括页内偏移 | `0` |
| 最终 PUSH、PUSH 检查或交换 | R、W、A、D | 栈槽地址，包括页内偏移 | `0` |

开启 `--enable-zicfiss` 后，`faults.cc` 对照 `backend/fu/NewCSR/CSREvents/TrapEntryMEvent.scala` 和 `TrapEntryHSEvent.scala` 更新接收级的两个 CSR。陷入 M 时写 `mtval2/mtinst`，陷入 HS 时写 `htval/htinst`，陷入 VS 时保留这两组寄存器。对于模型已支持的陷入，Guest Page Fault 写入 `GPA >> 2` 和表中指令值，其余写零。该规则与运行时 SSE 无关。RTL 的双重陷入和 RNMI 专用路径不在此范围内。

可用 `zicfiss-test v2.0` 的 A9-VU 连续检查这一行为。032 的 SSAMOSWAP.D 触发异常 23，`mtval2` 应为 `0x20040820`。033 的 SSPUSH 成功时该值仍然保留，随后 ECALL 陷入 M 态时才清零。用 `Faults,RiscvMisc,DiffValue` 跟踪可区分陷入写回和差分同步。

## 3. GEM5 代码入口和实现边界

### 译码和 CSR

`src/arch/riscv/decoder.cc` 在共享译码缓存前筛选候选编码，`insts/zicfiss.cc` 按当前线程的已提交状态生成宏指令或单项操作。每次展开都有独立的宏对象，便于区分相同 PC 的不同实例。禁用时 32 位 MOP 回到原有 Zimop 路径，压缩形式回退为 C.MOP。写入三个 xenvcfg 的指令在提交后重取年轻指令，避免使用旧 SSE 下的展开结果。

`isa.cc`、`regs/misc.hh` 和 `isa/formats/standard.isa` 处理权限、写掩码、显式 CSR 访问和状态复制。`insts/standard.cc` 使显式 SSP 读保持串行。软件检查异常由 `faults.hh` 中的 ShadowStackFault 提供，复用现有 trap 入口。

### 发射、访存和提交

- `configs/common/FUScheduler.py` 在 intIQ0 的第一个整数端口配置 SsCsr 和 SsCheck。`issue_queue.cc` 与 `inst_queue.cc` 为非推测读保留 IQ 位置，收到提交授权后才进入就绪队列。RTL 的 `Parameters.scala:344` 将它们放在 ALU0。`FuConfig.scala` 将 SSCHECK 声明为 `CertainLatency(0)`，CSR 为 `UncertainLatency()`。GEM5 的两个操作均采用 `opLat=1`。两套时序定义需通过发射、旁路和写回事件校准。
- `rename.cc` 在第 4 项的源已被捕获后消除第 5、6 项。后续释放和回滚沿用重命名历史。第 7 项不设置 IsNop，必须实际完成，并以 `SerializeAfter` 阻塞年轻指令的 dispatch。
- `insts/zicfiss.hh` 用 Request 的 ISA 标志区分页类型使能、PUSH Store、PUSH 检查、POP 和交换。`tlb.cc` 与 `pagetable_walker.cc` 在 L1、L2 和 PTW 检查权限，合并请求时区分访问语义。VS 分页且 HGATP 为 Bare 时保留访客 TLB 标识，L1 未命中直接遍历 VS 页表，省去 G 页表查询和两阶段 L2 捷径。
- `pmp.cc` 按左闭右开的范围匹配完整访问，防止最后一个栈槽越界误判。该修正和访客翻译选路也影响普通访问。`lsq_unit.cc` 保留访存重放和转发，关闭两条内部 Load 的提前唤醒。`dyn_inst.hh` 排除拆分项的值预测。
- `rob_hybrid.cc` 给八项分配一个独立的 Hybrid ROB 条目，跨批次的后续项续接原条目。`rob.cc` 和 `commit.cc` 先允许队头读取得授权，首项执行后等待全组完成。确定异常按顺序交给首项，无需等待可能永远无法唤醒的消费者。整组成功后依次退休并应用暂存的 SSP 写。禁止已就绪前缀提前释放 PUSH Store。需要重取本组的访存违例回到宏指令首项。

### NEMU 差分接口

本工作区的 NEMU 参考配置使用 RVH、RVV、FCSR、VCSR、SDTRIG 和 RV_CFI，未开启 Matrix。`src/cpu/difftest.hh` 在 FCSR 后依次放置 tselect、tdata1、tinfo、ssp，偏移为 1376、1384、1392、1400 字节。`difftest.cc` 静态检查布局并在加载参考库时检查 1408 字节的寄存器大小。构建开关会改变这个 ABI。

O3 对成功拆分指令仅在末项进入差分，异常由原有陷入路径处理。O3 和 SimpleCPU 共用 `BaseCPU::readDifftestCsrs` 填写初始快照。临时寄存器不作为软件可见的目的寄存器传入 NEMU。`src/cpu/base.cc` 在 NEMU 比较路径检查真实 SSP。SDTRIG 字段用于匹配寄存器布局，本次未实现完整的硬件触发器匹配。当前 PMA 也未细分 RTL 的全部 PBMT、NC 和设备组合。

## 4. 验证与复现

### 4.1 VU 隐式读取 VS 页表

仓库内的 `tests/test-progs/riscv-zicfiss/implicit-vs-read.S` 可独立汇编。它让 VU 执行 SSPUSH，栈槽 VA 为 `0x80300080`，对应 VS PTE 的 GPA 为 `0x80103800`。预热时先访问相邻的 G 叶子，令目标页表页的 G 叶子进入共享 L2。未预热时需要继续遍历到第 0 级。可用 `--debug-flags=TLB,Faults,PageTableWalkerTwoStage,DiffValue` 查看实际路径。

- 默认将 VS 页表页标为只读且 A=0。应陷入 M，cause=23，`mtval2=0x20040e00`，`mtinst=0x3000`，SSP 和栈槽保持不变。
- 定义 `HS` 将异常 23 委托给 HS，检查 `htval/htinst`，再用 ECALL 返回 M。
- 定义 `ACCESSED` 仅把 A 改为 1。只读页表页允许隐式读取，SSP 和栈槽都应更新。
- 三种配置各运行一次冷路径和一次 `WARM` 路径。程序仅在通过时执行 `m5_exit`，达到指令数上限算失败。

在仓库根目录运行以下 Bash 命令。默认使用工作区同级的 RISC-V 工具链和本仓库内的 NEMU 参考库。

```bash
set -e
prefix=${RISCV_PREFIX:-../riscv-gcc-16.1.0/bin/riscv64-unknown-elf-}
ref="$PWD/build/nemu-zicfiss-ref-src/build/riscv64-nemu-interpreter-so"
for path in cold warm; do
  for mode in m hs ok; do
    defs=()
    if [[ $path == warm ]]; then defs+=(--defsym WARM=1); fi
    if [[ $mode == hs ]]; then defs+=(--defsym HS=1); fi
    if [[ $mode == ok ]]; then defs+=(--defsym ACCESSED=1); fi
    out="build/zicfiss-implicit/$path-$mode"
    mkdir -p "$out"
    "${prefix}as" -march=rv64gch "${defs[@]}" -o "$out/test.o" \
      tests/test-progs/riscv-zicfiss/implicit-vs-read.S
    "${prefix}ld" -Ttext=0x80000000 -o "$out/test.elf" "$out/test.o"
    "${prefix}objcopy" -O binary "$out/test.elf" "$out/test.bin"
    build/RISCV/gem5.opt --outdir="$out" configs/example/kmhv3.py \
      --raw-cpt --generic-rv-cpt="$PWD/$out/test.bin" --maxinsts=3000 \
      --enable-difftest --difftest-ref-so="$ref" \
      --param='system.cpu[0].enable_skip_csr = False' > "$out/run.log" 2>&1
    grep 'because m5_exit instruction encountered' "$out/run.log"
  done
done
```

### 4.2 验证边界

`zicfiss-test v2.0` 的 `matrix.json` 列出 200 个程序、6,273 个唯一 ID。按镜像核对 UART 输出顺序、差分参考库、正常退出和全部 ID。A0 和 A8 检查分派重试，A9 检查最终 G 叶子，A12 的相邻 PUSH、SSRDP、POPCHK 序列适合用 `ROB,Commit,IEW,Schedule,Exec` 观察内部事件。

架构用例能检查寄存器、内存和异常可见结果。队列占用、写回计数、重放、错路取消和中断精确落点仍需与同版 RTL 的内部事件对照。当前工作区的 v2.0 矩阵仅有 43 条原始需求直接关联用例，不能据此推断 86 条规划需求已全部验收。

### 4.3 A12-U 的 O3 跟踪样例

对 v2.0 的 `a12_u_deps.bin` 首个用例，在 GEM5 配置脚本前加 `--debug-flags=ROB,Commit,IEW,Schedule,Exec --debug-start=2100000 --debug-end=2800000 --debug-file=trace.log`。下表记录了本次检查的动态实例。序号和 tick 仅用于定位日志，复测时应检查事件顺序。

| PC 和指令 | 动态序号 | Hybrid ROB 条目 | 分批加入的项数 | 八项共同退休 tick | 后继 SSRDP 分派 tick |
|---|---|---|---|---|---|
| `0x800003d4` SSPUSH | 18469–18476 | 10405 | 5 + 3 | 2476188 | 2476521 |
| `0x800003dc` SSPOPCHK | 18478–18485 | 10407 | 4 + 4 | 2485179 | 2485512 |

PUSH 的 18470 同时分配到 `sta0` 和 `std0`，18471 单独分配到 `ld0`。POP 的 18480 在 `intIQ0` 执行比较。两组的第 5、6 项均被消除，第 7 项实际发射。每组的后继 SSRDP 已拥有独立 ROB 条目，直到前组退休后的下一拍才进入 IQ。这条轨迹展示了 GEM5 的分派约束与 RTL 的入队约束之间的差别。
