# L1 LLDP 和 TP 定向回归

从 GEM5 根目录运行。需要 RISC-V GNU 交叉工具链和匹配的 NEMU
参考模型。脚本使用 `kmhv3.py`、单核、DDR4 和 NEMU 差分。
输出目录保留每组的 ELF、运行日志、配置、trace 和统计。

```bash
scons build/RISCV/gem5.opt \
  build/RISCV/mem/cache/prefetch/lldp_logic.test.opt \
  build/RISCV/mem/cache/prefetch/temporal_logic.test.opt --linker=gold -j32
build/RISCV/mem/cache/prefetch/lldp_logic.test.opt
build/RISCV/mem/cache/prefetch/temporal_logic.test.opt
python3 util/xs_scripts/lldp_tp/check.py "$HOME/.tmp/lldp-tp-check"
```

## 基址和重放

两次 load 之间最多记录两个 uop。`SHxADD` 只允许单独出现或作为第二个 uop。
普通立即数运算包括 `ADDI`、`ADDIW`、`SLLI`、`SLLIW`、`SRLI`、`SRLIW`、
`SRAI`、`SRAIW`、`ANDI`、`ORI`、`XORI`。

| 第一条 uop | 无第二条 | 普通立即数运算 | SH1ADD / SH2ADD / SH3ADD |
| --- | --- | --- | --- |
| 普通立即数运算 | 直接重放 | 直接重放 | 反推基址 |
| SH1ADD / SH2ADD / SH3ADD | 反推基址 | 仅记录依赖 | 仅记录依赖 |

原生 `sh2add rd, rs1, rs2` 的索引来自 `rs1`，基址来自 `rs2`。
GEM5 融合的 `sll2add` 把索引放在源槽 0，另外两个槽中有一个
`FuseTmpReg`。未融合的 `slli + add` 也允许交换加法的两个源。
三种形式都用同一条重放规则，左移量只接受 1、2、3。未融合时只替换
末尾的 `slli`，保留前一条普通运算。

RTL 在消费 load 发射时看到的是加立即数之前的 `src(0)`。
GEM5 在 LSQ 第一次拿到有效地址时采样。令 `F` 为第一条普通运算，
没有普通运算时取 `F(x) = x`。训练与重放共用各步的 RV64 运算语义。

```text
index = F(producer_value) << shift
base  = VA - sign_extend(imm12) - index
VA'   = base + (F(new_value) << shift) + sign_extend(imm12)
```

每个线程按 LQ 深度保存生产者写回值，槽号和动态序号共同校验归属。
基址和置信度保存在 L1 LLDT 的消费者规则里。未配对时保留原置信度，
基址改变时回到 1 并撤销旧请求。地址空间切换会清除相关规则和在途训练。
L2 只保留这类依赖信息。

`shadd.S` 同时运行三条原生链和一条可融合链，途中切换 `sh2add` 基址。
第二轮交换 ADD 的输入并插入 `sfence.vma`。第三轮用 `WITH_PREFIX`
覆盖 `andi`、`addiw` 和 BFS 的 `srli 6 → sh3add`，包括插入 `nop` 强制
不融合的路径和压缩指令融合的路径。检查器按 ELF 符号核对基址，
逐条验证重放地址，并检查基址变化后重新训练。
查看 `LLDPrefetcher` 的 `SHxADD` 日志和 `shAdd*` 统计。发射乱序可能使
切换附近的两个基址交错出现。

## TP 监控

启动参数为 `--l1d-enable-lldp --l1d-enable-tp`。在
`src/mem/cache/prefetch/Prefetcher.py` 定义以下默认值。运行时可用
`-P 'system.cpu[0].dcache.prefetcher.tp.backoff_cycles=30000'` 等参数覆盖。

| 子模块参数 | 默认值 | 作用 |
| --- | --- | --- |
| `lldp.base_threshold` | 3 | 重放所需的一致基址样本数 |
| `tp.enable_accuracy_monitor` | True | 启用发送暂停 |
| `tp.accuracy_window` | 1000 | 一个窗口内已知结果的 TP 行数 |
| `tp.unused_threshold` | 800 | 窗口结束时未使用行数达到或超过此值就暂停 |
| `tp.backoff_cycles` | 100000 | 暂停的周期数 |

监控统计首次需求命中和未使用淘汰，覆盖原生和协同 TP 请求。
暂停时清除待发队列，继续训练，已发请求不能撤回。GEM5 按缓存回调顺序
计数，未模拟 RTL 同拍多端口事件的仲裁。监控和基址配对为常数时间，
撤销只遍历有容量上限的预取队列，地址空间清除还会遍历 LQ 和 64 行 LLDT。
TP 置信表保留 64 组、4 路，组号为 `(hashPC ^ (hashPC >> 7)) & 63`。

`monitor.S` 构造重复的触发地址和随轮次变化的后续地址。为在短程序内
触发暂停，脚本将窗口、阈值和暂停周期改为 8、3、30000，并对照关闭监控
的同一程序。检查 `TemporalPrefetcher` 日志中的静默区间和恢复，
以及 `backoffs`、`pausedGroups`、`backoffDrops` 统计。最后一轮加入
`sh2add` 消费者，检查 `pausedCooperative` 和 `shAddIssued`，确认 TP
暂停也拦截协同请求，LLDP 仍能发射。默认阈值和 GAP PC 的组分布由单测
覆盖。定向回归不衡量 GAP 性能。
