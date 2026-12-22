# XiangShan Zicfilp 在 gem5 O3 中的详细设计

Zicfilp 是 RISC-V 的前向控制流保护扩展。启用保护后，部分间接跳转的目标地址必须以一条合法的 LPAD（落点指令）开头。如果指令缺失、地址未对齐或标签不匹配，处理器会在目标地址报告软件检查异常。

本文说明 gem5 如何按香山的设计实现这项检查。重点是译码和提交各自维护什么状态、执行单元如何读取 x7，以及分支预测错误或发生异常后如何恢复。

### 版本与运行环境

- 香山 RTL 版本为 `e81fa33704`。gem5 基于 XS-GEM5 `2e18878fb6`，包含本地 Zicfilp 修改。
- 使用 `configs/example/kmhv3.py` 配置昆明湖 V3 的 RV64 全系统乱序核（O3），覆盖 M、HS、U、VS、VU 五种模式。
- 指令和异常行为参考 RISC-V ISA v20260120 的 [非特权 CFI](https://docs.riscv.org/reference/isa/v20260120/unpriv/unpriv-cfi.html) 和 [特权 CFI](https://docs.riscv.org/reference/isa/v20260120/priv/priv-cfi.html) 章节。

### 文档结构

| 章节 | 内容 |
| --- | --- |
| 01–02　总体设计和指令规则 | 香山模块与 gem5 的对应关系，哪些跳转需要检查 LPAD |
| 03–04　译码和执行 | 多条指令如何依次传递状态，如何读取 x7 并比较标签 |
| 05–06　提交和重定向 | 异常优先级、提交顺序和分支预测错误后的恢复 |
| 07–08　CSR 和异常返回 | 各权限模式的使能位、异常委托和返回时的状态恢复 |
| 09–10　其他改动和文件清单 | FENCE.I、存储队列、检查点兼容和逐文件修改说明 |
| 11–12　验证和复现 | 回归结果、未覆盖的场景、运行命令和问题定位 |

### 验证结果

2026-12-21 使用 zicfilp-test v2.0 和配套的 NEMU 参考库进行差分测试。常规回归的 114 个程序共 1,362 个测试点，全部通过。A7 和 A8 的 55 个测试点需要外部事件注入，未计入上述结果。

## 01　总体设计与 RTL 映射

### 为什么要分别记录译码和提交状态

ELP（Expected Landing Pad）表示下一条指令是否必须是 LPAD。乱序核的译码进度通常领先于提交进度，所以需要分别记录两个值。

- Decode 用 `speculativeELP` 判断下一条接收的指令是否需要检查。预测错误时，译码器根据重定向来源恢复这个值。
- Commit 用 `archELP` 记录已提交指令的检查要求。发生异常时，处理器保存这个值，供异常返回时使用。

例如，JALR 已提交，目标 LPAD 已译码但尚未提交。译码器已检查过落点，推测 ELP 为 0。若此时发生异常，返回后仍需检查该 LPAD，所以架构 ELP 为 1。

![图 1　Zicfilp 状态与控制流。深蓝色代表主通路，绿色代表状态，橙色代表恢复路径。](zicfilp-pipeline.png)

### 模块对应关系

香山后端源码位于 `src/main/scala/xiangshan/backend/`。gem5 的 ISA 代码位于 `src/arch/riscv/`，流水线代码位于 `src/cpu/o3/`。

| 香山实现 | gem5 入口 | 映射方式 |
| --- | --- | --- |
| DecodeChannels 和 SpecZicfilp | `Decode::checkSpecZicfilp` | 按接收顺序检查指令，标记有效 LPAD 或记录异常。 |
| PseudoDecodeChannel | `LpadOp`、`DynInst` | 为 x7 预留源操作数，每次译码时决定是否读取。 |
| JumpUnit | `IEW::executeInsts` | 读取 x7，标签不匹配时记录异常。LPAD 本身不跳转。 |
| CtrlBlock | `Decode::squash` | 按重定向来源重建推测 ELP。 |
| ArchZicfilp、Rob | `Commit::commitHead` | 按顺序提交指令，更新架构 ELP，供异常处理使用。 |
| NewCSR | `targetLPE`、异常入口和 xRET | 按权限选择使能位，保存和恢复 ELP，使能变化后重新取指。 |

香山在 JumpUnit 比较标签。gem5 还会在重排序缓冲区（ROB）队首用已提交的 x7 复核落点，以发现前面阶段的漏检。

## 02　指令规则和状态保存位置

### 哪些跳转要求目标以 LPAD 开头

LPE 是当前权限模式下的检查开关。LPE 开启后，ELP 为 1（`LP_EXPECTED`）表示下一条必须是 LPAD，为 0（`NO_LP_EXPECTED`）表示没有这项要求。进入异常处理程序时，处理器把原来的 ELP 保存到相应的 xPELP 位。

下表中的 raw 表示指令编码，rs1 是基址寄存器，rd 是目的寄存器。本文用 xRET 统称已实现的 MRET 和 SRET。

| 指令或条件 | 判断方法 | 对后继指令的影响 |
| --- | --- | --- |
| JALR | `(raw & 0x707f) == 0x67`，取 `rs1 = raw[19:15]` | LPE 开启且 rs1 不为 x1、x5、x7 时，后继必须是 LPAD。 |
| C.JR、C.JALR | `raw[1:0]=0b10`，`raw[15:13]=0b100`，`raw[6:2]=0`，rs1 取自 `raw[11:7]` | rs1=0 时属于保留编码或 C.EBREAK。其余情况按 JALR 的规则判断。 |
| JAL、普通条件分支 | 直接跳转或条件分支 | 目标无需以 LPAD 开头。 |
| xRET | 使用保存的 xPELP 和返回目标的 LPE | 恢复中断或陷入前尚未完成的检查，见第 08 节。 |

当 LPE 开启时，JALR 是否要求检查取决于 rs1，与 rd 无关。例如 `jalr x0,0(x28)` 的目标必须是 LPAD，`jalr x1,0(x7)` 的目标则没有这个要求。

### LPAD 编码与标签

```text
 31                         12 11       7 6             0
+-----------------------------+----------+---------------+
|         label[19:0]         | rd = x0  | 0010111 AUIPC |
+-----------------------------+----------+---------------+
```

- LPAD 使用 `AUIPC x0` 的编码，即 `(raw & 0xfff) == 0x017`。指令地址必须是 4 的倍数。即使支持压缩指令，地址仅按 2 字节对齐也不满足要求。
- 标签取自指令的第 31 至 12 位。标签为 0 时，任意 x7 值都匹配。标签非零时，只比较 `x7[31:12]`，忽略 x7 的高 32 位和低 12 位。
- 仅当 LPE 和输入 ELP 都为 1 时才检查落点。其他情况下，`AUIPC x0` 作为提示指令执行，不改变寄存器值。

### 状态保存位置

Decode 为每个线程保存一个 `speculativeELP[tid]`。每条动态指令用 `ZicfilpLPADValid` 和 `ZicfilpHint` 记录本次译码结果。架构 ELP 只保存在 `MISCREG_ZICFILP_ELP` 中。它随寄存器文件一起保存，软件不能通过 CSR 编号直接读写。

## 03　Decode 如何传递推测 ELP

### 何时更新推测状态

香山 `decode/SpecZicfilp.scala` 用 valid 表示某个译码位置上有有效指令，用 fire 表示该指令已被接收。前者用于计算同组内各条指令看到的 ELP，后者决定下个周期保留的 ELP。

gem5 按顺序处理指令。Decode 确认要接收一条指令后，才调用 `checkSpecZicfilp`。流水线停顿时，等待中的指令不会重复改变 ELP。

| 函数 | 调用时机 | 处理方式 |
| --- | --- | --- |
| `decodeInsts` | 普通译码 | 跳过已丢弃的指令，在检查源寄存器和尝试融合前检查 LPAD。 |
| `decodeCompactedInsts` | 开启译码融合压紧功能时 | 跳过无效指令，确认本次可以接收队首指令后再检查。已有异常的指令不能融合。 |
| `resetStage`、`clearStates` | 流水线启动、接管或清空线程时 | 启动和接管时从架构 ELP 恢复。清空线程时将推测 ELP 清零。 |

目前可融合的两条指令都不会改变控制流，也不需要序列化执行。第一条指令若缺少要求的 LPAD，译码器会记录异常并阻止融合。如果融合成功，第一条不会要求第二条是 LPAD，第二条也不会要求后续指令是 LPAD。因此这条路径只需检查队首。

### 单条指令的处理顺序

```text
expected = enabled && speculativeELP[tid]
valid    = expected && isZicfilpLPAD(raw, pc)
if isZicfilpEncoding(raw):
    inst.setZicfilpLPAD(valid)
if expected && !valid && canRaiseZicfilp(inst.fault):
    inst.fault = ZicfilpSoftwareCheckFault
speculativeELP[tid] = enabled && isZicfilpJalr(raw)
```

译码器先用输入 ELP 检查当前指令，再根据当前指令计算下一条的 ELP。若发现异常，先将异常记录在这条动态指令上。若后来发现分支预测错误，处理器丢弃错误路径上的指令时也会丢弃相应异常。

### 多条指令连续译码的例子

下表假设已开启 LPE，按程序顺序列出状态变化。这些指令可以在不同周期被接收。

| 接收顺序 | 输入 ELP | 当前动作 | 输出 ELP |
| --- | --- | --- | --- |
| `jalr x0,0(x28)` | 0 | 要求目标执行 LPAD | 1 |
| `lpad 1`，地址对齐 | 1 | 置 LPADValid，等待标签比较 | 0 |
| `addi s1,s1,-1` | 0 | 正常执行 | 0 |
| `jalr x0,0(x5)` | 0 | 基址为 x5，无需检查目标 | 0 |

如果译码器接收 JALR 后暂停，推测 ELP 保持为 1，直到接收目标指令或发生重定向。

## 04　Rename 和 IEW 如何检查标签

### 如何确定一条指令是否读取 x7

程序可能通过直接跳转和受保护的间接跳转，多次到达同一地址。即使该地址的 `AUIPC x0` 编码没有变化，每次执行时是否需要检查标签也可能不同。因此，gem5 把是否检查记录在本次执行的动态指令中，避免修改多次执行共享的静态译码结果。

1. 译码时，`decoder.isa` 根据 rd 区分两种 AUIPC。rd 非零时执行原来的 AUIPC。rd 为零时使用 `LpadOp`，操作类型为 `IntJpOp`，预留 x7（`int_reg::T2`）作为源寄存器，不写目的寄存器。
2. Decode 调用 `DynInst::setZicfilpLPAD` 选择源寄存器。需要比较标签时设置 `ZicfilpLPADValid`。其余同编码指令设置 `ZicfilpHint`，使 `numSrcRegs()` 返回 0，避免等待 x7。
3. Rename 把 x7 映射到相应的物理寄存器。如果前面的加载、除法或 JALR 指令要写 x7，发射队列会等待该结果可用。这里直接使用现有的寄存器重命名机制。
4. 发射、执行和写回阶段（IEW）在 `IEW::executeInsts` 中检查标签。只有 LPADValid 为 1 且指令没有其他异常时，才通过 `getRegOperand(..., 0)` 读取 x7。标签不匹配时记录软件检查异常。当前实现中，标签为 0 的有效 LPAD 也会读取 x7，但比较结果总是匹配。

### A3 测试中的流水线记录

`A3-M-raw-001` 先把 x7 写成 4096，经 x28 跳到标签为 1 的 LPAD。以下记录取自默认配置下的 `a3_m_raw`，对应 PC `0x800001cc`、动态序号 1338。

| Tick | 流水级 | 观察结果 |
| --- | --- | --- |
| 513153 | Decode | `LPADValid=1`，该次执行要求检查。 |
| 513486 | Rename | x7 对应物理寄存器 84。 |
| 515151 | IEW | `label=0x1 x7=0x1000 match=1`。 |
| 515817 | Commit | 序号 1338 的 LPAD 提交。 |

日志显示，IEW 在提交前已完成标签比较。物理寄存器编号和 tick 只对应这次运行。另一个切换 LPE 的测试在同一目标地址分别使用 x7=4096 和 x7=0，标签为 1。前一次匹配，后一次触发软件检查异常。

### 目标指令是加载或存储指令时如何处理

如果目标处应当是 LPAD，译码器看到加载或存储指令时就能判定错误。若继续访问内存，地址翻译产生的异常可能覆盖原来的异常，拆分后的存储指令也可能一直等不到数据。

因此，两条分派路径都调用 `completeZicfilpMemFault`。它让这类指令跳过访存队列，并将指令标为已发射、已执行和可提交。这样 ROB 就能按程序顺序处理异常，指令不会实际完成访存。

## 05　Commit 如何保证精确异常

### 架构 ELP 何时更新

香山 `ArchZicfilp` 按程序顺序处理同周期提交的指令。gem5 的 `commitInsts` 逐条处理 ROB 队首指令。即使两条指令在同一周期提交，后一条也能看到前一条刚更新的架构 ELP。

`Commit::commitHead` 在队首指令执行完毕后读取 `archELP`。如果当前模式启用了检查，且 ELP 为 1，Commit 会在异常优先级允许的情况下重新检查编码、地址和标签。

IEW 读取重命名后的物理寄存器。Commit 则通过 `ThreadContext::getReg` 读取已提交的 x7。若前面已经记录了软件检查异常，Commit 会保留该异常。

| ROB 队首的情况 | 架构 ELP 的变化 |
| --- | --- |
| 指令尚未执行，或仍在等待前面的存储指令完成 | 等待期间保持原值。 |
| 成功提交受保护的 JALR | 将 ELP 置 1，要求跳转目标为 LPAD。 |
| 成功提交 LPAD 或其他普通指令 | 将 ELP 清零。如果目标缺少要求的 LPAD，就会先触发异常，无法正常提交。 |
| 进入异常处理程序 | 跳过正常提交时的更新，先保存原 ELP，再清零。 |
| MRET 或 SRET 成功 | `updateMiscRegs` 将返回目标所需的 retELP 写入架构 ELP。 |

### 异常优先级

Decode 和 Commit 都使用 `canRaiseZicfilp` 判断落点检查能否优先于已有异常。缺少 LPAD、地址未对齐或标签不匹配时，`ZicfilpSoftwareCheckFault` 将异常原因码设为 18，`xtval` 设为 2，`xepc` 指向出错的目标指令。这里的 x 代表接收异常的权限模式。

| 已有异常 | 处理方式 | 原因 |
| --- | --- | --- |
| 无 | 正常检查落点 | 不存在优先级冲突。 |
| 非法指令、虚拟指令、ECALL、EBREAK | 落点检查优先 | 在执行目标指令本身的操作前，先检查它是否为合法落点。 |
| 数据访问未对齐、访问错误、页故障或客户机页故障 | 落点检查优先 | 这些异常来自目标指令的数据访问。 |
| 取指故障、已有软件检查异常、中断及其他未列出的异常 | 保留原异常 | 例如，取指失败时还无法判定目标是否为 LPAD。 |

A6 中的 ECALL、EBREAK 和未对齐加载分别对应 `SyscallFault`、`BreakpointFault` 和 `AddressFault`。早期实现只判断 `InstFault`，因此在五种权限模式下共漏掉 15 个测试点。现在按异常类和原因码共同判断。EBREAK 用例只验证指令自身的异常，未覆盖外部调试触发器。

## 06　重定向与流水线恢复

### 分支预测错误时如何恢复 ELP

分支预测错误时，译码器需要知道正确路径的第一条指令是否必须为 LPAD。此时，架构 ELP 只反映已经提交的指令。分支之前可能还有一条已经译码、尚未提交的 LPAD，因此直接复制架构 ELP 可能导致重复检查。

香山 `CtrlBlock.scala` 在 xRET 返回时选择 retELP，其他情况根据引起重定向的指令和当前使能位确定 ELP。gem5 从 `commitInfo` 读取重定向原因，按下表顺序判断。

| `Decode::squash` 接收的信息 | 新的 speculativeELP | 原因 |
| --- | --- | --- |
| 有 `mispredictInst`，为受保护间接跳转 | 当前权限的 LPE | 应按该 JALR 的规则检查正确目标。 |
| 有 `mispredictInst`，如 BNE、直接跳转或无需检查的 JALR | 0 | 该分支没有要求目标执行 LPAD。 |
| 无上述指令，原因是 `SquashAfter` 或 `ThreadContext` | 读取架构 ELP | 此时应使用已经生效的架构状态，包括 xRET 恢复的 ELP。 |
| 其他来源，包括普通陷入和一般访存重放 | 0 | 这些事件本身不要求执行 LPAD。 |

### A10 第一次回跳时发生了什么

`A10-M-swap-001` 先把 t3 指向 train，执行 32 次循环，再把 t3 改为一条 NOP 的地址。测试预期最后一次跳转才触发软件检查异常。

```asm
branch:
    jalr zero, 0(t3)
    j    fail
train:
    lpad 1
    addi s1, s1, -1
    bnez s1, branch
```

第一次执行 BNE 时，计数器 s1 已从 32 减到 31。假设此时 JALR 已提交，LPAD 还在 ROB 中，架构 ELP 就仍为 1。如果译码器直接复制这个值，就会把下一轮 `branch` 处的 JALR 当成缺失 LPAD 的目标，提前报告异常。

BNE 本身不要求目标执行 LPAD，所以重定向时应将推测 ELP 清零。等译码器再次接收 JALR 时，再将推测 ELP 置 1，检查它的目标。

A12 mixed 交替通过直接和间接跳转到达同一地址。最后一次 BNE 不跳转时，如果发生重定向，也应根据 BNE 恢复 ELP。测试通过说明程序的执行结果正确。要确认预测器状态和重定向发生的具体周期，还需要查看流水线日志。

## 07　CSR 使能、可见性和刷新

### 当前模式和返回目标分别使用哪个使能位

`RiscvISA::targetLPE(xc, prv, virt)` 根据权限级别 PRV 和虚拟化状态 V 选择 LPE。Decode 和 Commit 传入当前模式。MRET 和 SRET 则先读取返回目标的 PRV 和 V，再调用同一个函数。异常处理程序和返回目标可能使用不同的使能位。

| 运行或返回模式 | PRV / V | CSR 地址与字段 | 掩码 |
| --- | --- | --- | --- |
| M | M / 0 | `mseccfg` 0x747，MLPE[10] | `0x400` |
| HS | S / 0 | `menvcfg` 0x30A，LPE[2] | `0x4` |
| VS | S / 1 | `henvcfg` 0x60A，LPE[2] | `0x4` |
| U、VU | U / 0 或 1 | `senvcfg` 0x10A，LPE[2] | `0x4` |

对于 mseccfg，`ISA::setMiscReg` 只允许写入 MLPE 位。senvcfg 的写掩码保留原有 CBO 字段并增加 LPE。复位时新增的两个寄存器都清零。

### 哪些权限模式可以读取保存位

| 保存位 | 可见范围 | 实现要点 |
| --- | --- | --- |
| `mstatus.MPELP[41]` | M 态状态寄存器 | 加入 mstatus 位域和写掩码，不暴露给 sstatus。 |
| `mstatus.SPELP[23]` | mstatus 以及非虚拟 sstatus 视图 | 状态位域、机器态写掩码与 S 态可见掩码同步更新。 |
| `vsstatus.SPELP[23]` | vsstatus 以及 V=1 下的 sstatus 视图 | VSSTATUS 和 VSSTATUS32 定义同一位，访问时选择虚拟寄存器组。 |

早期 U、VS、VU 异常用例读到的 cause、tval 和 epc 都正确，但 SPELP 为 0。异常入口已经写入第 23 位，读取 sstatus 时却被掩码过滤。因此，除了定义寄存器位，还要同步更新 `NEMU_SSTATUS_RMASK`、`NEMU_SSTATUS_WMASK` 和 `SSTATUS_MASK`。当前仅验证了 RV64 环境。

### 修改使能位后为什么要重新译码

写 CSR 的指令提交之前，后面的指令可能已经按旧的 LPE 完成译码。`DynInst::updateMiscRegs` 对比四个使能位所在的 CSR 写入前后的实际值。只有 `((old ^ value) & mask) != 0` 时，才报告使能位发生变化。

Commit 收到这个结果后，使用与 `isSquashAfter()` 相同的处理流程，丢弃后续指令并重新取指。若写回相同的 LPE，或只修改同一 CSR 中的其他位，Zicfilp 不会额外触发重新取指。

## 08　异常委托和 xRET 恢复

### 异常入口先保存 ELP，再清零

`RiscvFault::invoke` 按照现有的异常委托规则确定由哪个模式处理异常。切换权限前，处理器先读出架构 ELP，将它保存到接收模式对应的寄存器位，记录异常现场，最后清零架构 ELP。这样，异常处理程序的第一条指令无需满足原来跳转目标的 LPAD 要求。

| 接收模式 | 保存位 | 异常现场 |
| --- | --- | --- |
| M | `mstatus.MPELP` | `mcause / mtval / mepc` |
| HS | `mstatus.SPELP` | `scause / stval / sepc` |
| VS | `vsstatus.SPELP` | `vscause / vstval / vsepc` |

### 返回时分别确定保存位来源和目标权限

| 返回指令与执行位置 | 读取并清除的保存位 | 目标权限、虚拟化状态和 PC |
| --- | --- | --- |
| M 中的 MRET | `mstatus.MPELP` | MPP、MPV、mepc。目标为 M 时 V=0。 |
| M 或 HS 中的 SRET | `mstatus.SPELP` | SPP、清除前的 hstatus.SPV、sepc。 |
| VS 中的 SRET | `vsstatus.SPELP` | vsstatus.SPP、V=1、vsepc。 |

返回时，先根据执行 xRET 的模式读取保存位，再根据返回目标选择 LPE。只有保存位和目标 LPE 都为 1，才要求返回目标执行 LPAD。

```text
retELP = savedELP && targetLPE(targetPrv, targetVirt)
```

xRET 在执行阶段调用 `xc->setMiscReg`，把待写的值暂存在 `DynInst` 中。成功提交时，处理器写回 retELP 并清除保存位。即使目标模式关闭了检查，也要清除保存位。

这样，若本应出现 LPAD 的位置上是 xRET，ROB 仍能依据原来的 ELP 检查它。若 VTSR 禁止 VS 模式执行 SRET，处理器会报告虚拟指令异常（`HVFault`），保留原来的 SPELP。

### A5-VS-xret-008 中的 SRET 如何从 M 模式返回 VS 模式

1. M 模式下，软件把 mstatus.SPELP、mstatus.SPP 和 hstatus.SPV 都设为 1。四个使能位中只开启 henvcfg.LPE。sepc 指向一条 NOP。
2. 在 `0x80000c74` 执行 SRET 时，当前模式是 M，因此读取 mstatus.SPELP。SPP=1、SPV=1 表示返回 VS，因此用 henvcfg.LPE 计算出 retELP=1。
3. SRET 提交时清除 mstatus.SPELP 和 hstatus.SPV，写回 retELP。译码器从 `0x80000c78` 重新开始，要求第一条指令为 LPAD。
4. 该地址上是 NOP，因此触发软件检查异常，进入 M 模式。此时 `mcause=18`、`mtval=2`、`mepc=0x80000c78`、MPELP=1。后面的 ECALL 不会先提交。

如果误用 M 模式的 MLPE，或在读取返回目标前就清除 SPV，就会漏掉这次检查。

## 09　自修改代码与检查点兼容

### FENCE.I 为什么影响 A12

A12 第一次间接调用时，目标的第一条指令是合法的 LPAD。程序把它改写为 NOP，再执行 FENCE.I。第二次调用应当取到 NOP 并触发软件检查异常。如果仍取到原来的 LPAD，检查就会错误地通过。

```asm
    jalr ra, 0(t3)
    li   t0, 0x13
    sw   t0, 0(t3)
    fence.i
    jalr ra, 0(t3)
```

| 位置 | 风险 | 当前处理 |
| --- | --- | --- |
| `decoder.isa` 的 fence_i | 仅依靠序列化，后续指令仍可能使用旧内容 | 保留非推测与序列化属性，增加 `IsWriteBarrier` 和 `IsSquashAfter`。 |
| `Commit::commitHead`、`LSQ::flushStores` | 先前的代码写入可能尚未对取指可见 | 沿用原有屏障逻辑，等待存储队列（SQ）和存储缓冲区中较早的写入完成。 |
| `LSQUnit` 中的 `hasStoresToWBBefore` | 存储指令已提交，但 `commitStores` 尚未设置 canWB | 按序号查找仍有效且未完成的较早写入。即使 storesToWB 为零，也要检查队列。 |

FENCE.I 提交后，处理器丢弃后续指令并重新取指。这里没有为 LPAD 单独修改指令缓存或译码缓存。关闭 LPE 后，独立测试也确认了程序可以执行改写后的指令。

这些改动影响 O3 的通用屏障和存储队列逻辑。使用相同等待条件的其他操作也可能需要多等几个周期。目前只验证了功能，尚未测量对一般程序性能的影响。

### 旧检查点如何恢复寄存器

gem5 原生检查点按数组下标保存 `miscRegFile`。本次在 STATUS 后增加了隐藏 ELP，在 MENVCFG 后增加了 MSECCFG。若只在数组末尾补两个零，插入位置之后的寄存器就会读到错误的值。

`ISA::unserialize` 根据数组长度判断是否为旧布局。如果缺少这两个寄存器，就在对应位置插入零值，再按原来的逻辑处理计时器和 Matrix 寄存器。新布局保留已有值。今后若再次修改寄存器顺序，也要检查这段恢复逻辑。

验证时使用未启用 Matrix 的构建，从当前快照构造旧布局，并写入便于区分的寄存器值。两种布局读回后，203 个寄存器位置都与预期一致。该测试只验证寄存器映射，未覆盖其他历史布局或恢复后的长时间运行。裸机参数 `--raw-cpt` 加载的是二进制镜像，与这里的原生检查点恢复分开使用。

## 10　源码修改汇总

以 XS-GEM5 `2e18878fb6` 为基准，Zicfilp 实现修改了 13 个源码文件，新增 2 个头文件，共增加 461 行、删除 84 行。下表按目录列出全部 15 个文件，行数按“增加 / 删除”统计，不含文档、构建产物和日志。

两个目录各有一个 `zicfilp.hh`。ISA 目录中的头文件负责选择权限使能位，O3 目录中的头文件提供译码、执行和提交阶段共用的判断函数。

### RISC-V ISA 层　src/arch/riscv/

| 源文件 | 行数 | 修改内容和职责 |
| --- | --- | --- |
| [zicfilp.hh](../../src/arch/riscv/zicfilp.hh) | +39 / 0 | 新增。`targetLPE` 选择当前模式或返回目标的使能位，`zicfilpLPEMask` 返回使能位掩码。 |
| [regs/misc.hh](../../src/arch/riscv/regs/misc.hh) | +41 / −9 | 增加两项寄存器索引、mseccfg 地址和映射，定义 xPELP 位域及读写掩码。 |
| [isa.cc](../../src/arch/riscv/isa.cc) | +24 / 0 | 注册寄存器名称，限制 mseccfg 的可写位，兼容旧检查点。 |
| [isa/includes.isa](../../src/arch/riscv/isa/includes.isa) | +1 / 0 | 为生成的执行代码引入 ISA 层 Zicfilp 定义。 |
| [isa/formats/standard.isa](../../src/arch/riscv/isa/formats/standard.isa) | +16 / 0 | 新增 LpadOp 格式，保留标签立即数和 x7 源。 |
| [isa/decoder.isa](../../src/arch/riscv/isa/decoder.isa) | +57 / −59 | 拆分 AUIPC x0，合并 SRET 的重复字段处理，暂存 MRET、SRET 恢复值，补充 FENCE.I 属性。 |
| [faults.hh](../../src/arch/riscv/faults.hh) | +15 / 0 | 定义软件检查异常类，设置原因码 18 和 xtval 值 2。 |
| [faults.cc](../../src/arch/riscv/faults.cc) | +7 / 0 | 读取 archELP，按接收模式保存 xPELP，再清零架构 ELP。 |

### O3 流水线　src/cpu/o3/

| 源文件 | 行数 | 修改内容和职责 |
| --- | --- | --- |
| [zicfilp.hh](../../src/cpu/o3/zicfilp.hh) | +103 / 0 | 新增。共用指令编码、当前使能、JALR、对齐、标签与异常优先级判定。 |
| [decode.hh](../../src/cpu/o3/decode.hh) | +7 / 0 | 声明每线程 speculativeELP 和公共检查入口。 |
| [decode.cc](../../src/cpu/o3/decode.cc) | +53 / −1 | 实现两条译码路径的推测检查、初始化和重定向恢复。 |
| [dyn_inst.hh](../../src/cpu/o3/dyn_inst.hh) | +32 / −6 | 保存动态标志、屏蔽提示指令的 x7 依赖，返回 CSR 使能变化。 |
| [iew.cc](../../src/cpu/o3/iew.cc) | +37 / −2 | 跳过已记录软件检查异常的访存操作，比较标签并输出跟踪日志。 |
| [commit.cc](../../src/cpu/o3/commit.cc) | +25 / −2 | 复核 ROB 队首，提交时更新架构 ELP，LPE 变化时重新取指。 |
| [lsq_unit.cc](../../src/cpu/o3/lsq_unit.cc) | +4 / −5 | 检查已提交但尚未设置 canWB 的存储指令。 |

`commit.hh` 与基线一致，架构 ELP 只保存在 ISA 寄存器文件中。`rename.cc` 和 `lsq.cc` 沿用原有接口。生成的 C++ 文件由构建系统从 ISA 描述生成。

## 11　验证结果和未覆盖的场景

### 常规回归

2026-12-21 的 `kmhv3.py` 回归使用 `zicfilp-test v2.0/build/xs` 中的镜像。每个程序均要求参考库已加载、进程退出码为 0、正常到达 m5_exit、没有 FAIL 或 Difftest 错误，并逐项匹配测试点编号和顺序。下表按测试清单去重。

| 组别 | 程序数 | 通过 / 总点数 | 主要验证内容 |
| --- | --- | --- | --- |
| A0 | 10 | 86 / 86 | 权限、使能组合、动态切换及越权访问 |
| A1 | 25 | 540 / 540 | JALR、压缩跳转、rd 和 rs1 组合、直接跳转 |
| A2 | 10 | 60 / 60 | LPAD 识别、有效检查次数、对齐和地址边界 |
| A3 | 15 | 390 / 390 | 标签逐位比较、x7 连续写入、加载和除法的数据依赖 |
| A4 | 5 | 33 / 33 | 委托路径、异常现场和保存位 |
| A5 | 10 | 70 / 70 | MRET、SRET、目标使能和原址重试 |
| A6 | 9 | 53 / 53 | 故障优先级、访存副作用和低权限取指拒绝 |
| A9 | 5 | 80 / 80 | 不同指令位置组合、合法及缺失落点 |
| A10 | 5 | 15 / 15 | 训练同一间接跳转后切换目标 |
| A11 | 10 | 25 / 25 | 多条异常的程序顺序、连续跳转和落点 |
| A12 | 10 | 10 / 10 | 128 次混合循环、代码改写和 FENCE.I |
| **合计** | **114** | **1,362 / 1,362** | **常规回归未发现 Difftest 差异** |

### 独立验证

- 开启 `enableDecodeFusionCompaction` 后抽取 6 个程序，51 个点全部通过。A9 的 M 模式日志记录了 109 对融合指令。这些点与主回归重叠，不重复计数。
- 四个补充程序分别检查同一地址切换 LPE、MRET 自身作为错误落点、VS 下 VTSR 拒绝 SRET、关闭 LPE 后 FENCE.I 反复更新代码，均通过。
- 新旧两种原生检查点各比对了 203 个寄存器位置。A3 的 Rename 和 IEW 跟踪见第 04 节。

### 未覆盖范围

**A7 的 45 个测试点**需要在指定指令边界注入外部中断。**A8 的 10 个测试点**需要 Debug、RNMI 的入口、专用保存位和 DRET、MNRET 返回支持。当前普通陷入及 MRET、SRET 路径不能覆盖这些机制。

差分测试可以检查程序执行结果是否与 NEMU 一致。若要确认每个周期实际接收了几条指令、数据来自哪条旁路、何时丢弃了错误路径的指令，还需要查看硬件波形或专门的跟踪记录。嵌套异常、M 模式取指被拒绝、完整地址翻译和客户机页故障也需要补充测试。其他 CPU 模型、SMT 和 Matrix 构建尚未验证。

## 12　复现步骤与问题定位

### 编译和单程序运行

工作目录为 `GEM5-Zicfilp`。以下命令使用现有参考库以及同级测试目录中已生成的 XS 镜像。需要重新生成测试时，可在测试仓库执行 `make xs`。默认 UART 输出用于逐项核对 PASS。

```bash
scons build/RISCV/gem5.opt --linker=gold -j10
ref="$PWD/build/nemu-zicfilp-ref-src/build/riscv64-nemu-interpreter-so"
xs="../zicfilp-test v2.0/build/xs"
img=$(realpath "$xs/a5/a5_vs_xret.bin")
mkdir -p m5out
out=$(mktemp -d "$PWD/m5out/zicfilp-vs.XXXXXXXX")
./build/RISCV/gem5.opt -r -d "$out" configs/example/kmhv3.py \
  --raw-cpt --generic-rv-cpt="$img" --enable-difftest \
  --difftest-ref-so="$ref"
grep -E 'for difftest|A5-VS-xret-008|FAIL|panic|Exiting @' "$out/simout"
```

`-d` 后紧跟输出目录，`-r` 将输出重定向到该目录。配置脚本之后的参数交给 `kmhv3.py`。预期该镜像的 16 个点全部 PASS，包含 `A5-VS-xret-008 PASS`，并正常 m5_exit。上面的 grep 用于快速定位，不能代替逐项判定。

### 参考库和跟踪

本次使用的 NEMU 参考库启用了 `CONFIG_SHARE`、`CONFIG_RVH` 和 `CONFIG_RV_ZICFILP`。开启 `CONFIG_TVAL_EX_II` 是为了让非法指令异常的 tval 与 gem5 一致。关闭 `CONFIG_RV_CBO` 和 `CONFIG_RV_SSTC` 是为了匹配本次 gem5 的 envcfg 初值。这些配置与所选参考库和模拟器版本有关。

如需查看第 04 节中的 x7 依赖，将镜像换为 `a3/a3_m_raw.bin`，在配置脚本前加入以下参数。按照动态指令序号查找同一条指令在各阶段的记录，可以区分循环中多次执行的同一 PC。

```bash
--debug-flags=Decode,Rename,IEW,Commit --debug-file=trace.log
```

| 首个差异 | 建议按顺序查看 |
| --- | --- |
| 一启动就出现 envcfg 或非法指令 tval 差异 | 确认实际加载的 .so、参考库配置和两端 CSR 初值。 |
| xRET 目标 NOP 未陷入 | 查保存位来源、旧 SPV / MPV、目标 LPE、写回和冲刷后首条指令。 |
| 回跳时 JALR 自身报错 | 查 mispredictInst 所在 PC 和 speculativeELP 恢复来源。 |
| 标签或优先级不符 | 检查 LPADValid、x7 对应的物理寄存器、IEW 比较结果、异常类型和 ROB 队首指令。 |

本次回归的日志目录为 `m5out/zicfilp-review.0Oo8jEYK/`。常规回归和开启译码融合压紧功能后的结果分别见 `regression/summary.txt` 与 `compact/summary.txt`。逐程序日志位于 `regression/<组>/<程序>/run.log`。独立验证见 `probes.log`、`vtsr.log` 和 `reg-check.log`。这些记录是本地构建产物，不随源码仓库分发。
