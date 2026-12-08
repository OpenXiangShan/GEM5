# Hybrid ROB 压缩代码修改说明

本文说明 2026-09-20 的 former/latter entry 实现；初版 b2088a2 的指令配额已不适用于 Hybrid。附件只作为背景资料，不是新的修改指令。

## 1. 模型单位与配置

DynInst 表示一条动态指令；融合 DynInst 可能对应两条架构指令。ROB 保持原有扁平指令链表，执行、寄存器更新、异常和 difftest 仍逐条进行。物理容量以 entry 为单位，一个 entry 可以包含多个 DynInst。

标准入口为 `configs/example/kmhv3.py`：

```sh
--param="system.cpu[0].RobCompressPolicy='hybrid'"
```

内层引号必须保留，因为 gem5 将 `--param` 作为 Python 表达式求值。Hybrid 自动设置单线程、默认关闭值预测，并关闭 Load fusion、Constant Folding 和 MOVI elimination，但保留 register move elimination；`renameWidth=8`、`CROB_instPerGroup=8`、`commitWidth=8`。物理 ROB 容量沿用 352 entries。值预测不是 Hybrid 的禁止项，可以显式启用现有 load 值预测器。

当前值预测只应用于满足条件且只有一个目标寄存器的 load。这些 load 独占 C slot，带有禁止压缩属性时独占 N entry。值误预测通过 squash 恢复时，保留已经得到真实结果的 load，并清除所有年轻指令，与现有 slot 恢复边界一致。Selective cancellation 可以保留不受影响的年轻指令；存在已经发射的依赖指令时，回退到上述 squash 路径。预测检查和训练仍逐 DynInst 进行。以后若将值预测扩展到 Simple 指令，需要重新检查共享 S slot 内部的恢复边界。

通过 `--enable-value-prediction` 创建组合预测器：`predictors[0]` 是 IdealConstantLVP，`predictors[1]` 是 EStride。两者分别提供候选，有候选时由 `CVPConfidenceArb(counterBits=6)` 根据学习的置信度选择一个值；置信度相同时优先选择 `predictors[0]`。双方都不提供预测时，load 按原执行路径运行。使用 `--param` 调整子预测器的标量参数；`--param` 不能直接给 `valuePred` 赋一个新的 SimObject。

```sh
--enable-value-prediction \
--param='system.cpu[0].valuePred.predictors[0].satCounterBits=1' \
--param='system.cpu[0].valuePred.predictors[1].logMaxConfidence=1' \
--param='system.cpu[0].valuePred.predictors[1].thresholdPercent=0.0'
```

`commitWidth` 在 Hybrid 下限制每拍处理的物理 entry 数。独立 DynInst 提交配额的参数、判断和满额统计已整体删除；非 Hybrid 保留原有 group-window 默认行为。默认非 Hybrid 策略没有因此切换。

## 2. 入队计划与持久状态

`rob_hybrid.hh` 集中定义 planner 和 entry/slot 状态，`rob.hh` 通过类型别名保留原有 `ROB::Hybrid*` 接口。`HybridGroup` 保存 `formerLength`、`latterLength` 和规划类型，`memberCount()` 返回两者之和。规划类型仍区分 `NormalS/NormalC/NormalN` 以支持分类和分配统计；运行期 `HybridEntryType` 只有 `NORMAL/CC/CS/SC`。

`rob_hybrid.cc` 实现分类、批量入队、成员增删、配置检查、不变量检查和 slot redirect；`rob.cc` 保留共享指令链表、恢复 walker 和策略分派。

`classifyHybridInst()` 保留原来的 N > C > S 分类。N 单独占 entry；S 序列压缩成一个 slot；C 单独占一个 slot。现有流式配对规则及 Rename 窗口边界不变：

| 输入 | former / latter | 运行期类型 |
|---|---|---|
| SSSS | SSSS / 空 | NORMAL |
| CSSS | C / SSS | CS |
| SSSC | SSS / C | SC |
| CC | C / C | CC |
| SSSCSS | SSS / C；SS / 空 | SC；NORMAL |

`planHybridBatch()` 只规划，不改 ROB。Commit 用 `plan.size()` 检查容量，`insertHybridBatch()` 消费同一份计划。失败批次不消耗 fixedbuffer，成功后才分配 entry 和记录成员元数据。

每个 `HybridEntryState` 保存 id、运行期类型、formerRemaining、latterRemaining。`DynInst` 增加 `hybridEntryId` 和 `hybridSlotIsFormer`。剩余数量随实际成员增删更新，不能用原始计划长度替代。

`hybridEntries` 是 Hybrid 物理容量的唯一依据，`threadGroups` 仅供旧策略使用。`getThreadEntries()`、`canAllocate()`、`numFreeEntries()`、满空判断和共享容量查询统一按策略读取。初始化清理 entry 和 squash 状态。

## 3. 提交路径

`Commit::commitInsts()` 在 Hybrid 下以 entry 完成为预算单位，不再把 group 窗口展开为普通指令配额。同一 entry 的成员按序执行原有 `commitHead()` 及其后续架构动作，最后一名成员移除后才释放物理容量。

队头 entry 选择时检查其成员就绪状态；后续成员仍必须 readyToCommit。原有 fault、非投机和严格有序访问处理路径保留。异常或 squash-after 可以使 entry 只完成部分架构提交，此时剩余成员继续占 entry，下一拍或恢复路径再处理；不会撤销已经提交的成员。

正常完成和 squashed-head draining 分开统计，但 draining 也不能突破每拍物理 entry 宽度。DynInst 分布上限由 `commitWidth * CROB_instPerGroup` 给出，不硬编码 8 倍。

## 4. Slot-aware squash 与降级

`HybridSquashTarget` 携带 entryId、目标指令的 `targetSeqNum`、
`flushItself` 和预先计算的 `retainFormer`。entryId 选择物理 entry，
targetSeqNum 选择 entry 内的精确指令边界：

| 目标位置 | flushItself | 本 entry 保留内容 |
|---|---|---|
| entry 内目标指令 | true | 目标之前的成员 |
| entry 内目标指令 | false | 目标及之前的成员 |

所有 younger entries 都被清除；同一 entry 中目标之后的成员也被清除。
`ROB::squashHybrid()` 同时生成最后保留指令的序号，Commit 将同一边界交给
Rename、IQ 和 LSQ。`doSquash()` 和恢复工作量计算采用一致的成员选择；
NaiveCpt 使用归一化后的边界计算恢复代价。former/latter 表示 entry 的两侧，
不能替代同一侧内部的指令级顺序；共享 `CS/SC/S` slot 中目标之前的成员必须保留。

当最后一个 latter 成员被 squash，且目标保留非空 former，`removeMember()` 将 entry 降级为 NORMAL。id 不变，不重配对。整 entry 清空不算降级；former 已经全部架构提交时，也不会把 latter 重新标成 former。

trap、TC 和已退休指令的 squash-after 继续使用 `squashAll()` 的架构序号边界，允许异常出现在部分退休的 S slot 内部。普通 IEW redirect 在序号减一前查找原始目标；Commit 检出的访存顺序冲突也进入 slot-aware 路径。

## 5. 统计、复杂度与验证

复用分配 entry 数、DynInst 数、类型／长度分布和压缩率。新增：

- `rob.hybridDowngrades`：保留 former 的降级次数。
- `commit.hybridCommittedEntries`：正常退休释放的 entry 数。
- `commit.hybridDrainedEntries`：squashed-head draining 释放的 entry 数。

ROB trace 记录分配 id、成员 slot、移除原因、保留边界及降级，可结合分配和退休统计检查物理宽度、容量、恢复边界和成员守恒。

规划 O(renameWidth)，成员增删 O(1)。正常提交受 `commitWidth * CROB_instPerGroup` 限制；redirect 初始化最多扫描有界 ROB，逐拍 squash 沿用原有恢复宽度。完整不变量扫描只在 ROB debug 打开时执行。

构建和验证命令见 `src/cpu/o3/README.hybrid.md`。Planner 和 slot 边界测试作为本地开发辅助保留，不注册到项目构建，也不纳入 PR；文档提供正常的模拟器构建和 CoreMark/NEMU 全系统验证命令。

开启值预测的验证必须覆盖实际误预测：difftest 通过，并确认 `valuePred.VPpredicted` 和 `commit.squashDueToValuePrediction` 非零；两种方法的 `childOffered` 和 `childSelected` 都应非零。验证时可将 IdealConstantLVP 的 `satCounterBits` 设为 1，并将 EStride 的 `logMaxConfidence`、`thresholdPercent` 分别设为 1、0.0，以缩短预热并增加恢复覆盖；这些参数不作为性能比较配置。还应验证 selective flush，并区分取消依赖指令和回退到 squash 的路径。没有发生误预测的运行不能证明恢复路径正确。

## 6. 建模边界

`BaseO3CPU` 的单线程 RAB 默认值为 `numRABEntries=0`。`kmhv2.py` 和普通 `se.py` 继承该值。全系统配置 `kmhv3.py` 和 `idealkmhv3.py` 显式设置为 352 项，适用于包括 Hybrid 在内的单线程 ROB 策略。SE 模式下，`se.py --ideal-kmhv3` 也显式设置为 352 项。

设为 `0` 会同时关闭 RAB 容量限制和每周期映射写口限制，单线程仍记录映射占用及峰值。若要单独衡量容量的影响，应使用足够大的正容量作为对照，以保留相同的写口宽度和准入规则。SMT 不限制容量，也不记录 RAB 映射。

Rename 统计整数、浮点和向量目的映射，ROB 实际接收指令时才计入占用；包含 move elimination、重复物理映射和内部临时映射，写零寄存器、Misc、RMisc（包括 VL/VTYPE）和 CC 不计入。正容量按昆明湖 V3 `Rab.scala` 的两级准入规则，本拍入队后、回收前采样空位，许可下一拍使用。ROB 入队至少留 `renameWidth` 个空位，向 ROB 发出新一批指令至少留 `2 * renameWidth` 个；等于门槛可通过，门关闭时零写入指令也不能绕过。正容量小于两组宽度会在启动时报错。

gem5 在 Rename 输出端使用 Dispatch 许可，在 ROB 插入端使用普通入队许可。Rename 可暂存一组已重命名指令等待许可，先发送暂存组，再接收替换组；暂存映射仍到 ROB 接收时才计入占用。正容量下，多目的指令按映射数占用写口，必要时按指令边界拆批；单条指令需要的映射写入数若超过 `renameWidth`，Rename 会报错并终止模拟。沿用原有 commit/squash 序号边界回收；ROB 恢复时不入队，未复刻独立 RAB walk 状态机或严格的每拍回收带宽。

`rename.rabPeakOccupancy` 记录统计窗口内的最大实际占用（含窗口起点）。有 Rename 输入等待且最终停顿原因归为 `RABFull` 时，`rename.stallEvents::RABFull` 每周期最多计一次，同时记录线程 0 的分布项；单线程运行的 `rename.smtStallEvents_RABFull::0` 与总计数相等。该停顿原因包含 RAB 准入和映射写口宽度反压。Rename debug trace 记录 ROB 入队时的映射数和占用。

本改动明确建模 entry 占用、提交带宽和 slot 恢复选择，没有引入向量状态、flag tracker 或新流水级。值预测复用已有 load 预测、结果检查、训练和恢复路径。内部数据通路和每拍信号仍采用 gem5 原有抽象，不声称与 RTL 周期级等价。SPEC 大规模性能测试和专项中断压力验证不属于此次结果。

## 7. 性能 CI 入口补充

[manual-perf.yml](/nfs/home/kongqiuyuan/workspace/GEM5_20260909/GEM5/.github/workflows/manual-perf.yml) 使用现有的 `kmhv3.py` 配置选项；在 `extra_args` 中通过 --param 选择 Hybrid：

    --param="system.cpu[0].RobCompressPolicy='hybrid'"

kmhv3.py 检测到这个参数后，会自动设置 Hybrid 所需的单线程，默认关闭值预测，并关闭 Load fusion/Constant Folding/MOVI elimination、保留 register move elimination，同时设置 group 大小和提交参数。增加 `--enable-value-prediction` 可显式启用 IdealConstantLVP 与 EStride 的组合预测器；后续显式的 --param 设置仍可覆盖支持命令行赋值的参数。

[gem5-perf-template.yml](/nfs/home/kongqiuyuan/workspace/GEM5_20260909/GEM5/.github/workflows/gem5-perf-template.yml) 增加了 --param 参数的启动前检查。若输入被截断为 --param=system.cpu[0].numThrea 这类没有“参数值”的字符串，CI 会在启动 workload 前立即报出格式错误；否则每个 checkpoint 都会启动一次 gem5，再分别产生 KeyError，导致大量无关的 abort 文件。
