# 共同预热与计量开关实验

每个 workflow 用同一个模拟器提交跑两个切片，每个切片预热 20M 指令，计量 20M 指令。两个套件均固定为 load TLB 48 项和 store TLB 32 项，使用单核 kmhv3、关闭翻译压缩、仅允许 L2 来源的额外写入，并限制额外回填带宽。选择器由 CI 自己的 `workloads()` 与权重文件校验。

| 套件 | 切片 | 上一轮观察 |
|---|---|---|
| SPEC06 0.3c | `perlbench_diffmail_2097`、`milc_13081` | 前者少了翻译停顿，后者虽变快却没有额外条目的首次使用 |
| SPEC17 0.3c | `502.gcc_rate_refrate_03_ref32.opts-O5_4152`、`526.blender_rate_refrate_4517` | 前者出现污染，后者的额外回填全部发生在预热期 |

每套件跑“关→关、关→开、开→关、开→开”四个配置，再用相同参数独立重复一次关→关。共 10 个 CI run、20 个切片运行，能以相同的预热策略成对比较计量期处理。关→关重复用于验证相同配置的可复现性，不能估计其他配置的方差。

预热阈值所在 tick 的所有退休和访存沿用预热策略，统计清零后才切换新回填的准入策略。保留现有条目、替换状态和已排队的写入。每个切片的共享归档中，`m5out/dtlb-phase.csv` 记录切换边界、此后每 100,000 条指令和退出时的实际退休数、下一条架构 PC、tick 及计量期累计计数。一个周期可退休多条指令，因此同时保留目标和实际退休数。比较两个配置时先检查边界，再按相邻行作差。`stats.txt` 仍保留标准的预热与计量窗口。

从仓库根目录执行下列命令。只给分支和 SHA 会打印实验配置。`--submit` 会先读取 GitHub 现有记录，再发出缺少的实验。`--verify` 仅从 GitHub 核验运行编号、分支、提交和实际标题参数，更新本地回执。两条命令共用本目录台账，部分收齐时退出码为 2。

```sh
python3 -B papers/l1-dtlb/data/phase-ci/dispatch.py --ref "$experiment_branch" --sha "$experiment_sha"
python3 -B papers/l1-dtlb/data/phase-ci/dispatch.py --ref "$experiment_branch" --sha "$experiment_sha" --submit
python3 -B papers/l1-dtlb/data/phase-ci/dispatch.py --ref "$experiment_branch" --sha "$experiment_sha" --verify
```

完整的远端回执在 `run-index-zh.md`。每组提交的完整输入保存在 `runs.json`，包括 SPEC17 的 `checkpoints_cov0.3.json` 路径。后续性能比较应按具体切片配对。
