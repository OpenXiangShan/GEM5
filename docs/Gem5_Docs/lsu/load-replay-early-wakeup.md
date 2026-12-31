# Store 发射如何提前唤醒 load

[香山 RTL #6092](https://github.com/OpenXiangShan/XiangShan/pull/6092) 让等待地址的
load（C_MA）监听 STA，让等待转发数据的 load（C_FF）监听 STD。gem5 以
`IssueQue::issueToFu()` 中 store 微操作赢得端口的周期为 T。只被选中、随后又因
端口占用或操作数未就绪而发射失败的 store 不会触发唤醒。

| 等待原因 | 最早可以调用 `retryMem()` 的周期 | 条件 |
| --- | --- | --- |
| C_MA | T+1 | STA 进入 FU，物理 SQ 可写，load 已到达 `loadWhenToReplay` |
| C_FF，T 之前入队 | T | STD 正常发射且 `scheduleToExecDelay > 1` |
| C_FF，T 当拍入队、STD 重发或只有一级调度延迟 | T+1 | STD 成功写入 SQ（KMHV3 的 STD 执行延迟为一拍） |

## C_MA 如何找到对应的 STA

打开 `EnableReplayBasedMDP` 后，普通等待按 SQ 从老到新的顺序记录地址未就绪的
预测依赖。只有其中最年轻的 store 能提前唤醒 load。严格等待直接匹配 load 入队时
最后一条更老 store 的 SQ 索引。load 保存的是当时的 `storeQueue.end()`，所以
这个索引是 `sqIt.idx() - 1`。如果 SQ 队头已越过它，load 无需再等完成指针追上。

STA 到达时，若 load 仍在流水线里，IQ 记下这次唤醒，等 load 到达重放阶段才重试。
没有命中提前唤醒时，普通等待仍需所有预测地址就绪，严格等待仍看 `storeCompletedIdx`。

## C_FF 为什么能在 T 拍重试

KMHV3 的 STD 队列排在 load 队列之后。调度器初始化时预先生成一份先仲裁 STD
端口的顺序，仅在有前一拍留下的 C_FF 时使用。这样，已等待的 load 可以赶上
本拍的发射仲裁。指令选择和寄存器读端口仲裁顺序保持不变。

本拍新入队的 load 等 STD 实际写入 SQ 时再重试。物理 SQ 满导致 STD 推迟写入时，
执行路径不会把数据误判为就绪。

## 如何验证时序

准备一个 RISC-V ELF，分别用乘法依赖链延迟 store 的地址和数据，再用紧随其后的
load 读取同一地址。让地址依赖循环执行多次，使 MDP 有机会学习。将 `REPLAY_ELF`
设为该程序的路径，在仓库根目录运行以下命令。

```bash
build/RISCV/gem5.opt -d m5out/replay-wakeup \
    --debug-flags=IQ,Schedule,LoadPipeline,StorePipeline --debug-file=replay.log \
    configs/example/se.py --ideal-kmhv3 --warmup-insts-no-switch 0 -c "$REPLAY_ELF"
```

在 `replay.log` 中按序列号对照 store 的 `add to FUs`、对应 load 的 `C_MA` 或
`C_FF`、`retry MemRead` 和 `replayed to FU`。最后两项分别表示进入重试队列和
赢得发射端口，端口争用会把实际发射推迟。重试时 LSQ 会重新检查依赖和转发条件，
仍被阻塞的 load 可以再次重放。这里没有逐级模拟 RTL 的 OG/S0/S1 取消信号。
