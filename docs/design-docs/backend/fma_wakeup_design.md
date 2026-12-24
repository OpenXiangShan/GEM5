# 标量 FMUL / FMA 唤醒

FMA 计算 `A × B + C`。乘法阶段先用 A 和 B，加法阶段才需要 C。若只有 C 依赖上一条 FMA，后一条指令可以在前一条选出两拍后开始调度。若 A 和 C 共用前一条指令的结果，仍要等 A 就绪。提前唤醒只改变选择资格，RISC-V 解码器仍用一次融合运算产生结果和异常。

![FMUL 与 FMA 的执行延迟](image.png)
![FMA 加数的晚读时机](image-1.png)

图中性能数字来自原设计资料，未用于校准本模型。

## 从选择到结果旁路

以 KMHv3 的两级发射队列为例，生产者在 S 拍被选中，S+1 通过读写端口仲裁，S+2 通过旁路检查并离开发射队列，S+3 到达 FU。执行延迟 L 包含进入 FU 的这一拍，因此结果旁路时间为 T = S+2+L。普通唤醒 M2 在 T−2 到达，只有 FMA 第三个浮点源可用的 M4 在 T−4 到达。

| 生产者 | L | C 最早可选（M4） | 普通源最早可选（M2） | 结果旁路 T |
| --- | ---: | ---: | ---: | ---: |
| FMUL | 3 | S+1 | S+3 | S+5 |
| FMA | 4 | S+2 | S+4 | S+6 |

这些时间假定消费者已在队中且端口可用。`FuncUnitConfig.py` 给出 3、4 拍的流水延迟，`Scheduler::setCPU` 检查时序前提。`IssueQue::selectInst` 和 `scheduleInst` 共用 `portBusy` 预约输出，同一端口上的 FMA 和下一拍的 FMUL 不能同时占用同一完成槽。

`scheduleInst` 仲裁成功后才调用 `Scheduler::specWakeUpDependents`。对等深的队列，普通广播距此刻 L−1 拍。对 `wakeMatrix` 中支持 FMA 的目标队列，再发一次提前两拍的 `WakeKind::FmaAddend`。两者共用 `scheduleWakeup`，零延迟直接投递，其余在目标时钟沿前一个 tick 触发。

## 选择、确认和取数

`IssueQue::wakeUpDependents` 按物理寄存器遍历 `subDepGraph`，只唤醒同线程尚未就绪的源。M4 按浮点源的次序识别 C，只对广播时在队的消费者有效，不更新寄存器缓存。M2 到达支持 FMA 的队列时，即使 C 已经就绪，也先将源 IQ 记入该物理寄存器的 `multiplyWake`。
M2 到达后、写回前入队的标量浮点消费者，只有在唤醒通道连通且目标队列支持 `FloatMultAccOp` 时才能继承 M2，继承后仍保留依赖边。
独立的 FDIV 或 FADD 队列即使连通，也只有在队的指令能收到普通广播，晚入队的指令可能要等写回。当前 KMHv3 和 SpMT 的浮点队列均配置了 `FP_MAC()`。

若 C 在 T−4 使 FMA 被选中，`checkScoreboard` 在 T−2 检查到 M2 后才允许它在旁路数据尚未到达时离队。此时消费者在 T−1 进入 FU，T+2 执行融合运算，生产者在 T 已经给出结果。A、B 及普通消费者都要通过正常旁路检查，最早在 T 离队。依赖操作数值的 FDIV 仍由 `getOpLatency` 检查旁路有效性。

## 撤销与边界

- 推测唤醒保留依赖边，写回才清除。上游 load 失约时，`Scheduler::cancelDependents` 沿已就绪的边撤销下游，删除待发的唤醒事件、清除 M2 标记及发射流水中的失效项。操作数重新就绪后，未离队的消费者可再次参与选择。
- 标量乘法指令发生架构异常时，在 `bypassWriteback` 撤销依赖链，已离队的消费者等待精确异常清流水。已安排的 FU 完成事件仍归还 `wbOutstanding`。寄存器重新分配时 `addProducer` 重置标记，取消或已清流水的生产者不能广播。
- `enableFpSpecWakeup=False` 关闭 M4 和 M2 继承，保留通用推测唤醒和 3/4 拍延迟。`fpM2Hits`、`fpM4Hits` 按新就绪的源计数，包含撤销后再次唤醒的源。`fpOutputConflicts` 统计选择时碰到输出槽冲突的次数。

## 与 KMHv3 RTL 的对应

在 XiangShan 的 `backend/float/` 下，`FltIssueQueue.scala` 跟踪第三源，`FltIssuePipe.scala` 在不同阶段产生 FMUL 和 FMA 的 M4，并用 M2 确认。`FltExu.scala` 按 `fmaSrc3Wait` 在原值和旁路间选择。gem5 用固定延迟和 IQ 离队检查表达这段时序，未逐拍模拟加数多路选择器、独立的写口 M4 仲裁或 `FltRegionModule.scala` 中的 load M4。M4 和 M2 来自同一次成功发射。若未来允许 M2 独立丢失、改变发射深度或引入可变延迟的 M4 生产者，需要重新设计离队确认与恢复。
